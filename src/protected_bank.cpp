#include "protected_bank.hpp"
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/crypto.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <fcntl.h>
#include <unistd.h>
#include <fstream>
#include <set>
#include <sstream>
#include <array>
#include <algorithm>
#include <cwctype>
#include <clocale>
#include <cstdint>
extern "C" int argon2id_hash_raw(uint32_t, uint32_t, uint32_t, const void*, size_t, const void*, size_t, void*, size_t);

namespace de::vault {
namespace {
using Key = std::shared_ptr<EVP_PKEY>;
void require(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void wipe(std::string& value) { if (!value.empty()) OPENSSL_cleanse(value.data(),value.size()); value.clear(); }
void wipe(Bytes& value) { if (!value.empty()) OPENSSL_cleanse(value.data(),value.size()); value.clear(); }
void wipe(Json& value) {
    if (value.is_string()) wipe(value.get_ref<std::string&>());
    else if (value.is_structured()) for (auto& item : value) wipe(item);
    value.clear();
}
Bytes random(size_t count) { Bytes result(count); require(RAND_bytes(result.data(),static_cast<int>(count)) == 1,"Не удалось получить случайные данные"); return result; }
std::string hex(const Bytes& data) { static const char digits[]="0123456789abcdef"; std::string result; for (const auto c : data) { result+=digits[c>>4]; result+=digits[c&15]; } return result; }
std::string encode(const Bytes& data) { std::string result((data.size()+2)/3*4,'\0'); EVP_EncodeBlock(reinterpret_cast<unsigned char*>(result.data()),data.data(),static_cast<int>(data.size())); return result; }
Bytes decode(const std::string& text) {
    require(text.size()%4 == 0 && text.size() <= 96*1024*1024,"Неверный размер защищённых данных");
    Bytes result(text.size()/4*3+3); int length=EVP_DecodeBlock(result.data(),reinterpret_cast<const unsigned char*>(text.data()),static_cast<int>(text.size()));
    require(length >= 0,"Неверная кодировка");
    if (!text.empty() && text.back()=='=') --length;
    if (text.size()>1 && text[text.size()-2]=='=') --length;
    require(length >= 0,"Неверная кодировка"); result.resize(static_cast<size_t>(length));
    require(encode(result)==text,"Неверная кодировка"); return result;
}
Key keygen(int type) {
    std::unique_ptr<EVP_PKEY_CTX,decltype(&EVP_PKEY_CTX_free)> context(EVP_PKEY_CTX_new_id(type,nullptr),EVP_PKEY_CTX_free);
    require(context && EVP_PKEY_keygen_init(context.get())>0,"Не удалось создать ключ");
    if (type==EVP_PKEY_RSA) require(EVP_PKEY_CTX_set_rsa_keygen_bits(context.get(),3072)>0,"Не удалось задать RSA");
    EVP_PKEY* key=nullptr; require(EVP_PKEY_keygen(context.get(),&key)>0,"Не удалось создать ключ"); return Key(key,EVP_PKEY_free);
}
std::string export_key(const Key& key, bool secret) {
    const int size=secret ? i2d_PrivateKey(key.get(),nullptr) : i2d_PUBKEY(key.get(),nullptr);
    require(size>0,"Не удалось сериализовать ключ"); Bytes bytes(static_cast<size_t>(size)); auto* cursor=bytes.data();
    if (secret) i2d_PrivateKey(key.get(),&cursor); else i2d_PUBKEY(key.get(),&cursor);
    auto result=encode(bytes); wipe(bytes); return result;
}
Key import_key(const std::string& value, bool secret) {
    auto bytes=decode(value); const auto* cursor=bytes.data();
    auto* key=secret ? d2i_AutoPrivateKey(nullptr,&cursor,static_cast<long>(bytes.size())) : d2i_PUBKEY(nullptr,&cursor,static_cast<long>(bytes.size()));
    const bool consumed=cursor==bytes.data()+bytes.size(); wipe(bytes);
    require(key && consumed,"Неверный ключ"); return Key(key,EVP_PKEY_free);
}
Bytes derive(const std::string& password, const Bytes& salt) {
    Bytes key(32); require(salt.size()==32,"Неверная соль токена");
    require(EVP_PBE_scrypt(password.data(),password.size(),salt.data(),salt.size(),262144,8,1,512ULL*1024*1024,key.data(),key.size())==1,"Не удалось открыть токен"); return key;
}
Bytes argon(const std::string& password, const Bytes& salt) {
    require(salt.size()==32,"Неверная соль токена"); Bytes key(32);
    require(argon2id_hash_raw(3,262144,4,password.data(),password.size(),salt.data(),salt.size(),key.data(),key.size())==0,"Не удалось получить ключ Argon2id"); return key;
}
void password_rules(const std::string& password) {
    require(password.size()<=4096,"Пароль слишком длинный");
    std::setlocale(LC_CTYPE,"C.UTF-8"); std::mbstate_t state{}; size_t offset=0,count=0; bool letters=false,digits=false; std::wstring folded;
    while (offset<password.size()) { wchar_t c{}; const auto length=std::mbrtowc(&c,password.data()+offset,password.size()-offset,&state); require(length>0 && length<=password.size()-offset,"Неверная кодировка пароля"); offset+=length; ++count; letters|=std::iswalpha(c)!=0; digits|=std::iswdigit(c)!=0; folded+=std::towlower(c); }
    require(count>=8 && letters && digits,"Нужно минимум 8 символов, буквы и цифры");
    const std::vector<std::wstring> common={L"password",L"qwerty",L"пароль",L"йцукен",L"admin",L"welcome",L"letmein",L"abc123",L"asdfgh",L"zxcvbn",L"iloveyou",L"changeme",L"123456",L"1qaz2wsx"};
    for (const auto& word:common) require(folded.find(word)==std::wstring::npos,"Выберите менее очевидный пароль");
    std::set<wchar_t> unique(folded.begin(),folded.end()); require(unique.size()>=4,"Выберите менее очевидный пароль");
}
Json encrypt(const Bytes& key, const std::string& plain, const std::string& aad) {
    require(key.size()==32 && plain.size()<=64*1024*1024,"Неверный размер защищённого материала");
    auto nonce=random(12); Bytes cipher(plain.size()+16), tag(16); int length=0,total=0;
    std::unique_ptr<EVP_CIPHER_CTX,decltype(&EVP_CIPHER_CTX_free)> context(EVP_CIPHER_CTX_new(),EVP_CIPHER_CTX_free);
    require(context && EVP_EncryptInit_ex(context.get(),EVP_aes_256_gcm(),nullptr,key.data(),nonce.data())==1,"Не удалось зашифровать материал");
    require(EVP_EncryptUpdate(context.get(),nullptr,&length,reinterpret_cast<const unsigned char*>(aad.data()),static_cast<int>(aad.size()))==1,"Не удалось связать метаданные");
    require(EVP_EncryptUpdate(context.get(),cipher.data(),&length,reinterpret_cast<const unsigned char*>(plain.data()),static_cast<int>(plain.size()))==1,"Не удалось зашифровать материал"); total=length;
    require(EVP_EncryptFinal_ex(context.get(),cipher.data()+total,&length)==1,"Не удалось зашифровать материал"); total+=length; cipher.resize(static_cast<size_t>(total));
    require(EVP_CIPHER_CTX_ctrl(context.get(),EVP_CTRL_GCM_GET_TAG,16,tag.data())==1,"Не удалось защитить материал");
    return {{"nonce",encode(nonce)},{"ciphertext",encode(cipher)},{"tag",encode(tag)}};
}
std::string decrypt(const Bytes& key, const Json& encrypted, const std::string& aad) {
    auto nonce=decode(encrypted.at("nonce")), cipher=decode(encrypted.at("ciphertext")), tag=decode(encrypted.at("tag"));
    require(key.size()==32 && nonce.size()==12 && tag.size()==16 && cipher.size()<=64*1024*1024,"Неверный размер защищённого материала");
    std::string plain(cipher.size()+16,'\0'); int length=0,total=0;
    std::unique_ptr<EVP_CIPHER_CTX,decltype(&EVP_CIPHER_CTX_free)> context(EVP_CIPHER_CTX_new(),EVP_CIPHER_CTX_free);
    require(context && EVP_DecryptInit_ex(context.get(),EVP_aes_256_gcm(),nullptr,key.data(),nonce.data())==1,"Не удалось открыть материал");
    require(EVP_DecryptUpdate(context.get(),nullptr,&length,reinterpret_cast<const unsigned char*>(aad.data()),static_cast<int>(aad.size()))==1,"Не удалось открыть материал");
    require(EVP_DecryptUpdate(context.get(),reinterpret_cast<unsigned char*>(plain.data()),&length,cipher.data(),static_cast<int>(cipher.size()))==1,"Не удалось открыть материал"); total=length;
    require(EVP_CIPHER_CTX_ctrl(context.get(),EVP_CTRL_GCM_SET_TAG,16,tag.data())==1,"Не удалось проверить материал");
    if (EVP_DecryptFinal_ex(context.get(),reinterpret_cast<unsigned char*>(plain.data())+total,&length)!=1) { wipe(plain); throw std::runtime_error("Пароль неверен или данные подменены"); }
    plain.resize(static_cast<size_t>(total+length)); return plain;
}
std::string sign(const Key& key, const std::string& message) {
    std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),EVP_MD_CTX_free); size_t length=64; Bytes signature(length);
    require(context && EVP_DigestSignInit(context.get(),nullptr,nullptr,nullptr,key.get())==1 && EVP_DigestSign(context.get(),signature.data(),&length,reinterpret_cast<const unsigned char*>(message.data()),message.size())==1,"Не удалось подписать изменение");
    signature.resize(length); return encode(signature);
}
Bytes unwrap(const Key& key, const std::string& wrapped, bool sealing, const Bytes& input = {}, const std::string& label = "") {
    auto bytes=sealing ? input : decode(wrapped);
    std::unique_ptr<EVP_PKEY_CTX,decltype(&EVP_PKEY_CTX_free)> context(EVP_PKEY_CTX_new(key.get(),nullptr),EVP_PKEY_CTX_free);
    require(context && (sealing ? EVP_PKEY_encrypt_init(context.get()) : EVP_PKEY_decrypt_init(context.get()))>0,"Не удалось открыть ключ банка");
    require(EVP_PKEY_CTX_set_rsa_padding(context.get(),RSA_PKCS1_OAEP_PADDING)>0 && EVP_PKEY_CTX_set_rsa_oaep_md(context.get(),EVP_sha256())>0 && EVP_PKEY_CTX_set_rsa_mgf1_md(context.get(),EVP_sha256())>0,"Не удалось настроить шифрование ключа");
    if (!label.empty()) {
        auto* data=OPENSSL_memdup(label.data(),label.size()); require(data,"Не удалось задать контекст ключа");
        if (EVP_PKEY_CTX_set0_rsa_oaep_label(context.get(),data,static_cast<int>(label.size()))<=0) { OPENSSL_free(data); throw std::runtime_error("Не удалось задать контекст ключа"); }
    }
    size_t count=0;
    const auto run=[&](unsigned char* out,size_t* n) { return sealing ? EVP_PKEY_encrypt(context.get(),out,n,bytes.data(),bytes.size()) : EVP_PKEY_decrypt(context.get(),out,n,bytes.data(),bytes.size()); };
    require(run(nullptr,&count)>0,"Не удалось открыть ключ банка"); Bytes result(count);
    require(run(result.data(),&count)>0,"Не удалось открыть ключ банка"); result.resize(count); wipe(bytes); return result;
}
Json read_json(const std::filesystem::path& path,size_t limit = 1024*1024) {
    const int fd=::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_CLOEXEC); require(fd>=0,"Токен недоступен");
    struct stat status{}; if (fstat(fd,&status)!=0 || !S_ISREG(status.st_mode) || status.st_size<0 || static_cast<size_t>(status.st_size)>limit) { ::close(fd); throw std::runtime_error("Неверный файл токена"); }
    std::string bytes(static_cast<size_t>(status.st_size),'\0'); size_t position=0;
    while (position<bytes.size()) { const auto n=::read(fd,bytes.data()+position,bytes.size()-position); if (n<=0) break; position+=static_cast<size_t>(n); }
    ::close(fd); require(position==bytes.size(),"Токен отключён"); return Json::parse(bytes);
}
void write_json(const std::filesystem::path& path, const Json& value) {
    const auto temporary=path.string()+"."+hex(random(16)); const auto text=value.dump();
    const int fd=::open(temporary.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600); require(fd>=0,"Не удалось записать токен");
    size_t position=0; bool ok=true;
    while (position<text.size()) { const auto n=::write(fd,text.data()+position,text.size()-position); if (n<=0) { ok=false; break; } position+=static_cast<size_t>(n); }
    ok=ok && ::fsync(fd)==0; ::close(fd);
    if (!ok || ::rename(temporary.c_str(),path.c_str())!=0) { ::unlink(temporary.c_str()); throw std::runtime_error("Не удалось сохранить токен"); }
    const int directory=::open(path.parent_path().c_str(),O_RDONLY|O_DIRECTORY|O_CLOEXEC); require(directory>=0,"Токен отключён"); const bool synced=::fsync(directory)==0; ::close(directory); require(synced,"Не удалось сохранить каталог токена");
}
Json aad(const Json& payload) { auto header=payload; header.erase("cipher"); return header; }
void check_card(const Json& card) {
    const auto& id=card.at("identity"); const auto rsa=import_key(id.at("encryption_key"),false), ed=import_key(id.at("signing_key"),false);
    require(EVP_PKEY_base_id(rsa.get())==EVP_PKEY_RSA && EVP_PKEY_bits(rsa.get())>=3072 && EVP_PKEY_base_id(ed.get())==EVP_PKEY_ED25519,"Неверный тип ключа");
    require(verify(id,id.dump(),card.at("proof")),"Подпись удостоверения токена неверна");
}
}
void protect_process() {
    static bool protected_memory=false;
    if (protected_memory) return;
    const rlimit limit{0,0}; require(setrlimit(RLIMIT_CORE,&limit)==0 && prctl(PR_SET_DUMPABLE,0)==0,"Нельзя запретить дампы памяти");
    require(mlockall(MCL_CURRENT|MCL_FUTURE)==0,"Защищённому процессу нужен увеличенный лимит locked memory; работа с открытыми материалами запрещена");
    protected_memory=true;
}
bool usb_mount(const std::filesystem::path& path) {
    struct stat status{}; if (stat(path.c_str(),&status)!=0) return false;
    const auto sys=std::filesystem::path("/sys/dev/block")/(std::to_string(major(status.st_dev))+":"+std::to_string(minor(status.st_dev)));
    std::error_code error; auto physical=std::filesystem::canonical(sys,error); if (error) return false;
    if (physical.string().find("/usb")!=std::string::npos) return true;
    for (auto current=physical; current!="/"; current=current.parent_path()) { std::ifstream input(current/"removable"); int removable=0; if (input>>removable && removable==1) return true; }
    return false;
}
std::string hash(const std::string& value) { Bytes result(32); unsigned int size=0; require(EVP_Digest(value.data(),value.size(),result.data(),&size,EVP_sha256(),nullptr)==1,"Не удалось проверить данные"); return hex(result); }
std::string fingerprint(const Json& identity) { return hash(identity.dump()); }
bool verify(const Json& identity, const std::string& message, const std::string& signature) {
    try { const auto key=import_key(identity.at("signing_key"),false); auto bytes=decode(signature); std::unique_ptr<EVP_MD_CTX,decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(),EVP_MD_CTX_free);
        return EVP_PKEY_base_id(key.get())==EVP_PKEY_ED25519 && context && EVP_DigestVerifyInit(context.get(),nullptr,nullptr,nullptr,key.get())==1 && EVP_DigestVerify(context.get(),bytes.data(),bytes.size(),reinterpret_cast<const unsigned char*>(message.data()),message.size())==1;
    } catch (...) { return false; }
}
std::string revision_hash(const Json& revision) { return hash(revision.dump()); }
struct Token::Impl {
    std::filesystem::path root; std::string snapshot; Json card, header, state; Bytes password_key; Key rsa, ed; std::unique_ptr<KeyProvider> provider; struct stat volume{};
    std::string signature(const std::string& value) { return provider ? provider->sign(value) : sign(ed,value); }
    Bytes open_key(const std::string& value) { return provider ? provider->open_key(value) : unwrap(rsa,value,false); }
    void save() { auto text=state.dump(); auto encrypted=encrypt(password_key,text,header.dump()); wipe(text); write_json(root/header.at("blob").get<std::string>(),encrypted); snapshot=hash(header.dump()+encrypted.dump()); if (header.at("format")==2) write_json(root/"integrity.json",{{"digest",snapshot}}); }
    void trusted(const Json& other) { check_card(other); const auto& id=other.at("identity"); const auto token=id.at("token_id").get<std::string>(); require(token==card.at("identity").at("token_id").get<std::string>() || state.at("trusted").value(token,"")==fingerprint(id),"Ключ сотрудника не подтверждён вне сервера"); }
    Bytes bank_key(const Json& revision) {
        const auto& payload=revision.at("payload"); const auto author=payload.at("author").get<std::string>(); const auto& writer=payload.at("recipients").at(author).at("card");
        check_card(writer); require(verify(writer.at("identity"),payload.dump(),revision.at("signature")),"Изменение не подписано доверенным автором");
        const auto bank=payload.at("bank_id").get<std::string>(); require(state.at("anchors").contains(bank),"Сначала подтвердите банк и его контрольную версию вне сервера");
        const auto& anchor=state.at("anchors").at(bank); require(payload.at("version").get<int>()>=anchor.at("version").get<int>(),"Обнаружен откат версии");
        require(payload.at("version")!=anchor.at("version") || revision_hash(revision)==anchor.at("hash").get<std::string>(),"Подмена контрольной версии");
        require(payload.at("version")==anchor.at("version") && revision_hash(revision)==anchor.at("hash").get<std::string>(),"Сначала проверьте подписанную историю изменений");
        const auto id=card.at("identity").at("token_id").get<std::string>(); const auto& grant=payload.at("recipients").at(id);
        require(grant.at("card")==card,"Публичный ключ токена подменён"); auto key=open_key(grant.at("wrapped_key")); require(key.size()==32,"Неверный ключ банка"); return key;
    }
    Json document(const Json& revision) { auto key=bank_key(revision); auto plain=decrypt(key,revision.at("payload").at("cipher"),aad(revision.at("payload")).dump()); auto result=Json::parse(plain); wipe(plain); return result; }
    Json seal(Json payload,const Json& document,const Bytes& key) { auto plain=document.dump(); payload["cipher"]=encrypt(key,plain,aad(payload).dump()); wipe(plain); return {{"payload",payload},{"signature",signature(payload.dump())}}; }
};
Json Token::create(const std::filesystem::path& mount,const std::string& password,const std::string& user,KeyProvider* provider) {
    protect_process();
    require(password.size()>=12 && password.size()<=1024,"Пароль токена должен содержать минимум 12 символов");
    const auto root=mount/".digital-examen-token"; require(!std::filesystem::exists(root),"На носителе уже есть токен");
    std::filesystem::create_directory(root); std::filesystem::permissions(root,std::filesystem::perms::owner_all);
    const auto rsa=provider ? Key{} : keygen(EVP_PKEY_RSA), ed=provider ? Key{} : keygen(EVP_PKEY_ED25519);
    Json identity=provider ? provider->public_identity().at("identity") : Json{{"format",1},{"token_id",hex(random(16))},{"user_id",user},{"encryption_key",export_key(rsa,false)},{"signing_key",export_key(ed,false)}};
    Json card=provider ? provider->public_identity() : Json{{"identity",identity},{"proof",sign(ed,identity.dump())}}; check_card(card); require(identity.at("user_id").get<std::string>()==user,"Токен принадлежит другому сотруднику");
    const auto salt=random(32); auto password_key=derive(password,salt); Json state{{"rsa",provider ? "" : export_key(rsa,true)},{"ed",provider ? "" : export_key(ed,true)},{"trusted",Json::object()},{"anchors",Json::object()}};
    Json header{{"format",1},{"card",card},{"salt",encode(salt)},{"blob",hex(random(24))}};
    for (int i=0;i<64;++i) write_json(root/hex(random(24)),{{"data",encode(random(256))}});
    auto text=state.dump(); const auto encrypted=encrypt(password_key,text,header.dump()); wipe(text); wipe(state); wipe(password_key);
    write_json(root/header.at("blob").get<std::string>(),encrypted); write_json(root/"token.json",header); return card;
}
Json Token::provision(const std::filesystem::path& mount,const std::string& id,const std::string& user,const std::string& retired) {
    require(id.size()==32 && id.find_first_not_of("0123456789abcdef")==std::string::npos && !user.empty(),"Неверный идентификатор");
    require(retired.empty() || (retired.size()==32 && retired.find_first_not_of("0123456789abcdef")==std::string::npos && retired!=id),"Неверный отозванный токен");
    const auto root=mount/".digital-examen-token";
    if (std::filesystem::exists(root)) {
        require(!std::filesystem::is_symlink(root) && !retired.empty() && read_json(root/"descriptor.json").at("token_id")==retired,"На носителе уже есть токен");
        std::filesystem::rename(root,mount/(".digital-examen-token.revoked-"+retired+"-"+hex(random(8))));
    }
    require(std::filesystem::create_directory(root),"На носителе уже есть токен");
    std::error_code permissions_error; std::filesystem::permissions(root,std::filesystem::perms::owner_all,permissions_error);
    Json descriptor{{"format",2},{"token_id",id},{"user_id",user}}; write_json(root/"descriptor.json",descriptor); return descriptor;
}
Json Token::activate(const std::filesystem::path& mount,const std::string& password,const std::string& user) {
    protect_process(); password_rules(password); const auto root=mount/".digital-examen-token";
    require(!std::filesystem::is_symlink(root),"Неверный каталог токена"); const auto descriptor=read_json(root/"descriptor.json");
    require(descriptor.at("format")==2 && descriptor.at("user_id")==user,"Токен принадлежит другому сотруднику");
    require(!std::filesystem::exists(root/"token.json"),"Повторная активация запрещена");
    const auto rsa=keygen(EVP_PKEY_RSA), ed=keygen(EVP_PKEY_ED25519);
    Json identity{{"format",1},{"token_id",descriptor.at("token_id")},{"user_id",user},{"encryption_key",export_key(rsa,false)},{"signing_key",export_key(ed,false)}};
    Json card{{"identity",identity},{"proof",sign(ed,identity.dump())}}; const auto salt=random(32); auto key=argon(password,salt);
    Json state{{"rsa",export_key(rsa,true)},{"ed",export_key(ed,true)},{"trusted",Json::object()},{"anchors",Json::object()}};
    Json header{{"format",2},{"card",card},{"salt",encode(salt)},{"blob",hex(random(24))},{"kdf",{{"name","argon2id"},{"memory_kib",262144},{"passes",3},{"parallelism",4}}}};
    auto plain=state.dump(); const auto encrypted=encrypt(key,plain,header.dump()); wipe(plain); wipe(state); wipe(key);
    const auto auxiliary=keygen(EVP_PKEY_ED25519);
    write_json(root/"auxiliary.json",{{"scope","auxiliary-only"},{"private_key",export_key(auxiliary,true)},{"public_key",export_key(auxiliary,false)}});
    write_json(root/header.at("blob").get<std::string>(),encrypted); write_json(root/"token.json",header); write_json(root/"integrity.json",{{"digest",hash(header.dump()+encrypted.dump())}}); return card;
}
Json Token::prove(const Json& challenge) {
    require(unlocked() && present(),"Токен заблокирован");
    const auto& payload=challenge.at("payload"); require(payload.at("operation")=="activate" && payload.at("token_id")==impl->card.at("identity").at("token_id") && payload.at("card_hash")==hash(impl->card.dump()),"Неверная проверка активации");
    require(impl->header.at("format")==2 && !impl->provider,"Неверный формат активации");
    auto secret=unwrap(impl->rsa,challenge.at("encrypted_secret"),false,{},"de-station-token-activation-v1"); require(secret.size()==32,"Неверная проверка ключа");
    return {{"card",impl->card},{"proof",impl->signature(payload.dump())},{"secret",encode(secret)}};
}
Json Token::sign_action(const Json& payload) {
    require(unlocked() && present(),"Токен заблокирован");
    const auto operation=payload.at("operation").get<std::string>();
    require(operation=="delete" || operation=="unlocked" || operation=="locked" || operation=="connected" || operation=="disconnected","Операция не разрешена");
    return {{"token_id",impl->card.at("identity").at("token_id")},{"payload",payload},{"signature",impl->signature(payload.dump())}};
}
void Token::reattach(const std::filesystem::path& mount) {
    const auto root=mount/".digital-examen-token"; require(!std::filesystem::is_symlink(root),"Неверный каталог токена");
    require(hash(read_json(root/"token.json").dump()+read_json(root/impl->header.at("blob").get<std::string>()).dump())==impl->snapshot,"Криптографические данные токена изменились");
    require(stat(root.c_str(),&impl->volume)==0,"Токен отключён"); impl->root=root;
}
Token::Token(const std::filesystem::path& mount,const std::string& password,std::unique_ptr<KeyProvider> provider) : impl(std::make_unique<Impl>()) {
    protect_process();
    impl->root=mount/".digital-examen-token"; require(!std::filesystem::is_symlink(impl->root),"Неверный каталог токена");
    require(stat(impl->root.c_str(),&impl->volume)==0,"Токен недоступен"); impl->header=read_json(impl->root/"token.json");
    require(impl->header.at("format")==1 || impl->header.at("format")==2,"Неизвестный формат токена"); const auto blob=impl->header.at("blob").get<std::string>(); require(blob.size()==48 && blob.find_first_not_of("0123456789abcdef")==std::string::npos,"Неверный файл токена");
    if (impl->header.at("format")==2) { const auto integrity=read_json(impl->root/"integrity.json"); require(integrity.at("digest")==hash(impl->header.dump()+read_json(impl->root/blob).dump()),"Токен повреждён или изменён. Передайте его ответственному сотруднику"); }
    impl->card=impl->header.at("card"); check_card(impl->card); if (impl->header.at("format")==2) {
        require(impl->header.at("kdf")==Json{{"name","argon2id"},{"memory_kib",262144},{"passes",3},{"parallelism",4}},"Неверные параметры Argon2id");
        impl->password_key=argon(password,decode(impl->header.at("salt")));
    } else impl->password_key=derive(password,decode(impl->header.at("salt")));
    const auto encrypted=read_json(impl->root/blob); impl->snapshot=hash(impl->header.dump()+encrypted.dump());
    auto plain=decrypt(impl->password_key,encrypted,impl->header.dump()); impl->state=Json::parse(plain); wipe(plain);
    if (provider) { require(provider->public_identity()==impl->card && provider->present() && provider->unlocked(),"Аппаратный токен не подтверждён"); impl->provider=std::move(provider); return; }
    impl->rsa=import_key(impl->state.at("rsa"),true); impl->ed=import_key(impl->state.at("ed"),true);
    require(export_key(impl->rsa,false)==impl->card.at("identity").at("encryption_key").get<std::string>() && export_key(impl->ed,false)==impl->card.at("identity").at("signing_key").get<std::string>(),"Ключ токена подменён");
}
Token::Token(const std::filesystem::path& mount,const Json& sealed,const Bytes& session_key) : impl(std::make_unique<Impl>()) {
    protect_process(); auto plain=decrypt(session_key,sealed,"de-station-session-v2"); auto state=Json::parse(plain); wipe(plain);
    impl->header=state.at("header"); impl->snapshot=state.at("snapshot"); impl->card=impl->header.at("card");
    impl->password_key=decode(state.at("password_key")); impl->state=state.at("state"); wipe(state);
    impl->rsa=import_key(impl->state.at("rsa"),true); impl->ed=import_key(impl->state.at("ed"),true); reattach(mount);
}
Json Token::seal_session(const Bytes& session_key) {
    require(unlocked() && present(),"Токен отключён");
    Json value{{"header",impl->header},{"snapshot",impl->snapshot},{"password_key",encode(impl->password_key)},{"state",impl->state}};
    auto plain=value.dump(); wipe(value); const auto result=encrypt(session_key,plain,"de-station-session-v2"); wipe(plain); return result;
}
Token::~Token() { lock(); }
Json Token::public_identity() const { return impl->card; }
bool Token::present() const { struct stat current{}; try { if (hash(read_json(impl->root/"token.json").dump()+read_json(impl->root/impl->header.at("blob").get<std::string>()).dump())!=impl->snapshot) return false; } catch (...) { return false; } return (!impl->provider || impl->provider->present()) && stat(impl->root.c_str(),&current)==0 && current.st_dev==impl->volume.st_dev && current.st_ino==impl->volume.st_ino && std::filesystem::exists(impl->root/"token.json"); }
bool Token::unlocked() const { return impl->provider ? impl->provider->unlocked() : bool(impl->rsa); }
void Token::lock() { if (impl->provider) impl->provider->lock(); impl->rsa.reset(); impl->ed.reset(); wipe(impl->password_key); wipe(impl->state); }
void Token::trust(const Json& card,const std::string& verified_fingerprint) { require(unlocked() && present(),"Токен заблокирован"); check_card(card); require(fingerprint(card.at("identity"))==verified_fingerprint,"Отпечаток ключа не совпал"); impl->state["trusted"][card.at("identity").at("token_id").get<std::string>()]=verified_fingerprint; impl->save(); }
void Token::anchor(const std::string& bank,int version,const std::string& head,const std::string& owner) {
    require(unlocked() && present() && version>0 && head.size()==64,"Неверная контрольная версия");
    bool known=owner==fingerprint(impl->card.at("identity")); for (const auto& value : impl->state.at("trusted")) known|=value.get<std::string>()==owner;
    require(known,"Владелец банка не подтверждён вне сервера");
    const auto old=impl->state.at("anchors").value(bank,Json::object()); require(old.empty() || (version>=old.at("version").get<int>() && (version!=old.at("version") || head==old.at("hash").get<std::string>())),"Контрольная версия не может быть отозвана");
    impl->state["anchors"][bank]={{"version",version},{"hash",head},{"owner",owner}}; impl->save();
}
Json Token::create_bank(const Json& contents,const std::vector<Json>& editors,const Json& school_recovery) {
    require(contents.is_object() && !contents.contains("_history_keys") && contents.at("name").is_string() && !contents.at("name").get<std::string>().empty() && contents.at("parallel").is_number_integer() && contents.at("parallel").get<int>()>=1 && contents.at("parallel").get<int>()<=11,"Неверное описание банка");
    require(unlocked() && present(),"Токен заблокирован"); if (!school_recovery.is_null()) { impl->trusted(school_recovery); require(school_recovery.at("identity").at("token_id")!=impl->card.at("identity").at("token_id"),"Нужен отдельный школьный токен восстановления"); }
    const auto id=impl->card.at("identity").at("token_id").get<std::string>(); Json recipients=Json::object(); auto key=random(32);
    auto add=[&](const Json& card,const char* role) { impl->trusted(card); recipients[card.at("identity").at("token_id").get<std::string>()]={{"card",card},{"role",role},{"wrapped_key",encode(unwrap(import_key(card.at("identity").at("encryption_key"),false),"",true,key))}}; };
    if (!school_recovery.is_null()) add(school_recovery,"recovery"); for (const auto& editor : editors) add(editor,"editor"); add(impl->card,"owner");
    Json payload{{"format",1},{"bank_id",hex(random(16))},{"version",1},{"epoch",1},{"parents",Json::array()},{"author",id},{"owner",id},{"operation","create"},{"recipients",recipients}};
    const auto revision=impl->seal(payload,contents,key); wipe(key); anchor(payload.at("bank_id"),1,revision_hash(revision),fingerprint(impl->card.at("identity"))); return revision;
}
Json Token::edit(const Json& revision,const Json& contents) {
    require(contents.is_object() && !contents.contains("_history_keys") && contents.at("name").is_string() && !contents.at("name").get<std::string>().empty() && contents.at("parallel").is_number_integer() && contents.at("parallel").get<int>()>=1 && contents.at("parallel").get<int>()<=11,"Неверное описание банка");
    require(unlocked() && present(),"Токен заблокирован"); auto key=impl->bank_key(revision); auto payload=revision.at("payload");
    const auto id=impl->card.at("identity").at("token_id").get<std::string>(); const auto role=payload.at("recipients").at(id).at("role"); require(role=="owner" || role=="editor","Токен не имеет права редактировать банк");
    payload["author"]=id; payload["version"]=payload.at("version").get<int>()+1; payload["parents"]=Json::array({revision_hash(revision)}); payload["operation"]="edit"; payload.erase("cipher");
    auto current=impl->document(revision); auto document=contents; require(!contents.contains("_history_keys"),"Служебные ключи нельзя менять как содержимое банка"); if (current.contains("_history_keys")) document["_history_keys"]=current.at("_history_keys"); auto result=impl->seal(payload,document,key); wipe(key); wipe(current); wipe(document); return result;
}
void Token::read(const Json& revision,const std::function<void(const Json&)>& visitor) {
    require(unlocked() && present(),"Токен заблокирован"); auto key=impl->bank_key(revision); auto plain=decrypt(key,revision.at("payload").at("cipher"),aad(revision.at("payload")).dump()); wipe(key);
    auto contents=Json::parse(plain); wipe(plain); if (contents.contains("_history_keys")) { wipe(contents["_history_keys"]); contents.erase("_history_keys"); } try { visitor(contents); } catch (...) { wipe(contents); throw; } wipe(contents);
}
void Token::read_version(const std::vector<Json>& chain,const std::function<void(const Json&)>& visitor) {
    require(unlocked() && present() && !chain.empty(),"Нет проверяемой истории"); const auto& head=chain.back(); require(chain.front().at("payload").at("bank_id")==head.at("payload").at("bank_id"),"Подмена банка"); auto current=impl->document(head);
    for (size_t i=1;i<chain.size();++i) { const auto& payload=chain[i].at("payload"); require(payload.at("bank_id")==head.at("payload").at("bank_id") && payload.at("version").get<int>()==chain[i-1].at("payload").at("version").get<int>()+1 && std::find(payload.at("parents").begin(),payload.at("parents").end(),Json(revision_hash(chain[i-1])))!=payload.at("parents").end(),"Подмена исторической версии"); }
    const auto& target=chain.front(); const auto& payload=target.at("payload"); const auto author=payload.at("author").get<std::string>(); require(verify(payload.at("recipients").at(author).at("card").at("identity"),payload.dump(),target.at("signature")),"Подпись исторической версии неверна");
    const auto epoch=std::to_string(payload.at("epoch").get<int>()); auto key=payload.at("epoch")==head.at("payload").at("epoch") ? impl->bank_key(head) : decode(current.at("_history_keys").at(epoch));
    auto plain=decrypt(key,payload.at("cipher"),aad(payload).dump()); auto document=Json::parse(plain); wipe(plain); wipe(current); if (document.contains("_history_keys")) { wipe(document["_history_keys"]); document.erase("_history_keys"); }
    try { visitor(document); } catch (...) { wipe(document); throw; } wipe(document);
}
void Token::merge_edits(const std::vector<Json>& history,const Json& branch,const std::function<void(const Json&)>& visitor) {
    require(!history.empty(),"Нет общей версии для слияния"); const auto& base=history.front(); const auto& head=history.back(); const auto& payload=branch.at("payload"); const auto& previous=base.at("payload");
    require(payload.at("bank_id")==previous.at("bank_id") && payload.at("operation")=="edit" && payload.at("version").get<int>()==previous.at("version").get<int>()+1 && payload.at("parents")==Json::array({revision_hash(base)}) && payload.at("recipients")==previous.at("recipients") && payload.at("epoch")==previous.at("epoch") && payload.at("owner")==previous.at("owner"),"Ветка не относится к общей версии");
    const auto author=payload.at("author").get<std::string>(); const auto& grant=previous.at("recipients").at(author); require((grant.at("role")=="owner" || grant.at("role")=="editor") && verify(grant.at("card").at("identity"),payload.dump(),branch.at("signature")),"Ветка не подписана редактором");
    Json base_document; read_version(history,[&](const Json& value) { base_document=value; }); auto current=impl->document(head);
    const auto epoch=std::to_string(payload.at("epoch").get<int>()); auto key=payload.at("epoch")==head.at("payload").at("epoch") ? impl->bank_key(head) : decode(current.at("_history_keys").at(epoch));
    auto plain=decrypt(key,payload.at("cipher"),aad(payload).dump()); auto local=Json::parse(plain); wipe(plain);
    if (current.contains("_history_keys")) { wipe(current["_history_keys"]); current.erase("_history_keys"); } if (local.contains("_history_keys")) { wipe(local["_history_keys"]); local.erase("_history_keys"); }
    auto result=merge(base_document,local,current); try { visitor(result); } catch (...) { wipe(base_document); wipe(current); wipe(local); wipe(result); throw; } wipe(base_document); wipe(current); wipe(local); wipe(result);
}
Json Token::resolve(const std::vector<Json>& history,const Json& branch,const Json& contents) {
    merge_edits(history,branch,[](const Json&) {}); auto revision=edit(history.back(),contents); revision["payload"]["parents"].push_back(revision_hash(branch)); revision["signature"]=impl->signature(revision.at("payload").dump()); return revision;
}
Json Token::change_access(const Json& revision,const std::vector<Json>& recipients,const std::string& operation,const std::string& new_owner) {
    require(unlocked() && present(),"Токен заблокирован"); const auto id=impl->card.at("identity").at("token_id").get<std::string>(); const auto& previous=revision.at("payload"); const auto role=previous.at("recipients").at(id).at("role");
    require((role=="owner" && (operation=="grant" || operation=="revoke")) || (role=="recovery" && operation=="recover"),"Токен не может менять доступ");
    Json contents=impl->document(revision); auto old_key=impl->bank_key(revision); contents["_history_keys"][std::to_string(previous.at("epoch").get<int>())]=encode(old_key); auto payload=previous; payload.erase("cipher"); payload["epoch"]=payload.at("epoch").get<int>()+1; payload["version"]=payload.at("version").get<int>()+1; payload["parents"]=Json::array({revision_hash(revision)}); payload["operation"]=operation; payload["author"]=id;
    if (operation=="recover") payload["owner"]=new_owner; const auto owner=payload.at("owner").get<std::string>(); auto key=random(32); Json grants=Json::object(); bool recovery=false;
    for (const auto& item : recipients) { impl->trusted(item.at("card")); const auto token=item.at("card").at("identity").at("token_id").get<std::string>(); const auto assigned=token==owner ? std::string("owner") : item.at("role").get<std::string>(); require(assigned=="owner" || assigned=="editor" || assigned=="recovery","Неверная роль"); recovery|=assigned=="recovery"; grants[token]={{"card",item.at("card")},{"role",assigned},{"wrapped_key",encode(unwrap(import_key(item.at("card").at("identity").at("encryption_key"),false),"",true,key))}}; }
    require(grants.contains(owner) && recovery && grants.contains(id),"Нужны владелец, подписант и школьное восстановление"); payload["recipients"]=grants; auto result=impl->seal(payload,contents,key); wipe(key); wipe(contents); return result;
}
void Token::accept(const std::vector<Json>& history) {
    require(unlocked() && present() && !history.empty(),"Нет проверяемой истории"); const auto bank=history.front().at("payload").at("bank_id").get<std::string>(); require(impl->state.at("anchors").contains(bank),"Нужна независимая контрольная версия банка"); auto anchor=impl->state.at("anchors").at(bank); Json previous;
    for (const auto& revision : history) {
        const auto& payload=revision.at("payload"); require(payload.at("bank_id").get<std::string>()==bank,"Подмена банка"); const int version=payload.at("version"); const auto digest=revision_hash(revision);
        if (version==anchor.at("version") && digest==anchor.at("hash").get<std::string>()) { previous=payload; continue; }
        require(!previous.empty() && version==anchor.at("version").get<int>()+1 && std::find(payload.at("parents").begin(),payload.at("parents").end(),anchor.at("hash"))!=payload.at("parents").end(),"Разрыв или откат подписанной истории");
        const auto author=payload.at("author").get<std::string>(); require(previous.at("recipients").contains(author),"Автор не имел доступа к предыдущей версии"); const auto& grant=previous.at("recipients").at(author); const auto role=grant.at("role");
        require(verify(grant.at("card").at("identity"),payload.dump(),revision.at("signature")),"Подпись истории неверна");
        if (payload.at("operation")=="edit") require((role=="owner" || role=="editor") && payload.at("recipients")==previous.at("recipients") && payload.at("owner")==previous.at("owner") && payload.at("epoch")==previous.at("epoch"),"Редактор подменил доступ");
        else require((role=="owner" || (role=="recovery" && payload.at("operation")=="recover")) && payload.at("epoch").get<int>()==previous.at("epoch").get<int>()+1,"Неавторизованная смена ключей");
        anchor["version"]=version; anchor["hash"]=digest; previous=payload;
    }
    require(!previous.empty(),"Контрольная версия не найдена в истории"); impl->state["anchors"][bank]=anchor; impl->save();
}
Json merge(const Json& base,const Json& local,const Json& remote) {
    if (local==remote || remote==base) return {{"value",local},{"conflicts",Json::array()}};
    if (local==base) return {{"value",remote},{"conflicts",Json::array()}};
    if (!base.is_object() || !local.is_object() || !remote.is_object()) return {{"value",local},{"conflicts",Json::array({{{"path",""},{"base",base},{"local",local},{"remote",remote}}})}};
    Json value=Json::object(), conflicts=Json::array(); std::set<std::string> keys;
    for (const auto* object : {&base,&local,&remote}) for (auto it=object->begin();it!=object->end();++it) keys.insert(it.key());
    for (const auto& key : keys) {
        const bool b=base.contains(key), l=local.contains(key), r=remote.contains(key);
        if (l==r && (!l || local.at(key)==remote.at(key))) { if (l) value[key]=local.at(key); continue; }
        if (b==l && (!b || base.at(key)==local.at(key))) { if (r) value[key]=remote.at(key); continue; }
        if (b==r && (!b || base.at(key)==remote.at(key))) { if (l) value[key]=local.at(key); continue; }
        if (b && l && r) { auto item=merge(base.at(key),local.at(key),remote.at(key)); value[key]=item.at("value"); for (auto conflict : item.at("conflicts")) { conflict["path"]="/"+key+conflict.at("path").get<std::string>(); conflicts.push_back(conflict); } }
        else { if (l) value[key]=local.at(key); conflicts.push_back({{"path","/"+key},{"base",{{"present",b},{"value",b ? base.at(key) : Json()}}},{"local",{{"present",l},{"value",l ? local.at(key) : Json()}}},{"remote",{{"present",r},{"value",r ? remote.at(key) : Json()}}}}); }
    }
    return {{"value",value},{"conflicts",conflicts}};
}
Session::Session(std::unique_ptr<Token> value,std::chrono::seconds timeout,std::function<void()> callback) : token(std::move(value)),activity(std::chrono::steady_clock::now()),idle(timeout),on_lock(std::move(callback)) {
    require(idle>=std::chrono::seconds(1) && idle<=std::chrono::minutes(15),"Неверное время блокировки"); watcher=std::jthread([this](std::stop_token stop) { while (!stop.stop_requested()) { std::this_thread::sleep_for(std::chrono::milliseconds(100)); if (token && !token->present() && on_lock) on_lock(); std::lock_guard guard(mutex); if (token && token->unlocked() && (!token->present() || std::chrono::steady_clock::now()-activity>=idle)) { token->lock(); if (on_lock) on_lock(); } } });
}
Session::~Session() { watcher.request_stop(); if (watcher.joinable()) watcher.join(); lock(); }
void Session::lock() { std::lock_guard guard(mutex); if (token) token->lock(); }
void Session::use(const std::function<void(Token&)>& action,bool user_activity) { std::lock_guard guard(mutex); require(token && token->unlocked() && token->present() && std::chrono::steady_clock::now()-activity<idle,"Защищённые материалы заблокированы"); if (user_activity) activity=std::chrono::steady_clock::now(); action(*token); }
Synchronizer::Synchronizer(Session& session,std::function<std::vector<Json>()> fetch,std::function<void(Token&)> flush,std::function<void(const std::string&)> status) {
    worker=std::jthread([&session,fetch=std::move(fetch),flush=std::move(flush),status=std::move(status)](std::stop_token stop) { while (!stop.stop_requested()) { for (int i=0;i<300 && !stop.stop_requested();++i) std::this_thread::sleep_for(std::chrono::milliseconds(100)); if (stop.stop_requested()) break; try { session.use([](Token&) {},false); const auto history=fetch(); session.use([&](Token& token) { if (!history.empty()) token.accept(history); flush(token); },false); status("synced"); } catch (...) { status("locked_or_conflict"); } } });
}
CaptureProtection capture_protection(bool enable,const std::function<bool(bool)>& platform) { return platform ? (platform(enable) ? CaptureProtection::enforced : CaptureProtection::unsupported) : CaptureProtection::unsupported; }
CipherOutbox::CipherOutbox(std::filesystem::path path) : root(std::move(path)) { std::filesystem::create_directories(root); require(!std::filesystem::is_symlink(root),"Неверный каталог зашифрованных версий"); std::filesystem::permissions(root,std::filesystem::perms::owner_all); }
void CipherOutbox::enqueue(const Json& revision) {
    require(revision.is_object() && revision.size()==2 && revision.contains("payload") && revision.contains("signature"),"Неверный зашифрованный пакет");
    const auto& payload=revision.at("payload"); const std::set<std::string> fields{"format","bank_id","version","epoch","parents","author","owner","operation","recipients","cipher"};
    require(payload.size()==fields.size(),"Открытые данные запрещены в очереди"); for (auto it=payload.begin();it!=payload.end();++it) require(fields.contains(it.key()),"Открытые данные запрещены в очереди");
    const auto author=payload.at("author").get<std::string>(); require(verify(payload.at("recipients").at(author).at("card").at("identity"),payload.dump(),revision.at("signature")),"Пакет не подписан");
    write_json(root/(revision_hash(revision)+".json"),revision);
}
Json CipherOutbox::flush(const std::function<Json(const Json&)>& send) {
    Json result=Json::array(); std::vector<std::pair<std::filesystem::path,Json>> pending;
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        const auto name=entry.path().filename().string(); if (name.size()!=69 || !name.ends_with(".json") || std::filesystem::exists(root/(name.substr(0,64)+".ack"))) continue;
        const auto revision=read_json(entry.path(),96*1024*1024); const auto digest=revision_hash(revision); require(name==digest+".json","Подмена зашифрованной очереди");
        pending.emplace_back(entry.path(),revision);
    }
    std::sort(pending.begin(),pending.end(),[](const auto& a,const auto& b) { const auto& x=a.second.at("payload"); const auto& y=b.second.at("payload"); return std::make_pair(x.at("bank_id").template get<std::string>(),x.at("version").template get<int>()) < std::make_pair(y.at("bank_id").template get<std::string>(),y.at("version").template get<int>()); });
    for (const auto& entry : pending) {
        const auto& revision=entry.second; const auto digest=revision_hash(revision);
        const auto receipt=send(revision); require(receipt.at("hash").get<std::string>()==digest,"Квитанция относится к другому изменению"); write_json(root/(digest+".ack"),{{"hash",digest},{"conflict",receipt.value("conflict",false)}}); result.push_back(receipt);
    }
    return result;
}
}
