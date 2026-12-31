#include "protected_bank.hpp"
#include <fstream>
#include <iostream>
#include <openssl/evp.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
using namespace de::vault;
void check(bool value) { if (!value) throw std::runtime_error("personal regression"); }
template<class F> void denied(F action) { bool failed=false; try { action(); } catch (...) { failed=true; } check(failed); }
std::string encoded(const Bytes& data) { std::string result((data.size()+2)/3*4,'\0'); EVP_EncodeBlock(reinterpret_cast<unsigned char*>(result.data()),data.data(),static_cast<int>(data.size())); return result; }
Json challenge(const Json& card,const Bytes& secret) {
    const auto text=card.at("identity").at("encryption_key").get<std::string>(); Bytes der(text.size());
    const auto size=EVP_DecodeBlock(der.data(),reinterpret_cast<const unsigned char*>(text.data()),static_cast<int>(text.size())); check(size>0);
    const auto* cursor=der.data(); std::unique_ptr<EVP_PKEY,decltype(&EVP_PKEY_free)> key(d2i_PUBKEY(nullptr,&cursor,size),EVP_PKEY_free); check(bool(key));
    std::unique_ptr<EVP_PKEY_CTX,decltype(&EVP_PKEY_CTX_free)> context(EVP_PKEY_CTX_new(key.get(),nullptr),EVP_PKEY_CTX_free);
    check(context && EVP_PKEY_encrypt_init(context.get())>0 && EVP_PKEY_CTX_set_rsa_padding(context.get(),RSA_PKCS1_OAEP_PADDING)>0);
    check(EVP_PKEY_CTX_set_rsa_oaep_md(context.get(),EVP_sha256())>0 && EVP_PKEY_CTX_set_rsa_mgf1_md(context.get(),EVP_sha256())>0);
    const std::string label="de-station-token-activation-v1"; auto* label_data=OPENSSL_memdup(label.data(),label.size()); check(label_data);
    check(EVP_PKEY_CTX_set0_rsa_oaep_label(context.get(),label_data,static_cast<int>(label.size()))>0);
    size_t count=0; check(EVP_PKEY_encrypt(context.get(),nullptr,&count,secret.data(),secret.size())>0); Bytes cipher(count);
    check(EVP_PKEY_encrypt(context.get(),cipher.data(),&count,secret.data(),secret.size())>0); cipher.resize(count);
    return {{"payload",{{"operation","activate"},{"token_id",card.at("identity").at("token_id")},{"card_hash",hash(card.dump())},{"challenge",std::string(64,'c')}}},{"encrypted_secret",encoded(cipher)}};
}
int main(int argc,char** argv) {
    try {
        if (argc!=2) return 2;
        protect_process();
        const auto root=std::filesystem::path(argv[1]); std::filesystem::create_directories(root);
        std::ofstream(root/"keep.txt")<<"keep";
        const std::string id(32,'a'), password="Надёжная фраза 7391";
        Token::provision(root,id,"17");
        check(!std::filesystem::exists(root/".digital-examen-token/auxiliary.json") && !std::filesystem::exists(root/".digital-examen-token/token.json"));
        denied([&] { Token::provision(root,id,"17"); });
        denied([&] { Token::activate(root,password,"18"); });
        denied([&] { Token::activate(root,"qwerty123","17"); });
        const auto card=Token::activate(root,password,"17");
        denied([&] { Token::activate(root,password,"17"); });
        denied([&] { Token wrong(root,"Неверный пароль 7391"); });
        Token token(root,password);
        const Bytes secret(32,7); const auto request=challenge(card,secret); const auto proof=token.prove(request);
        check(proof.at("secret")==encoded(secret) && verify(card.at("identity"),request.at("payload").dump(),proof.at("proof")));
        const Json contents{{"name","ПРИВАТНЫЙ БАНК"},{"parallel",9},{"subject","Математика"},{"positions",15},{"task","СЕКРЕТНОЕ УСЛОВИЕ"}};
        const auto first=token.create_bank(contents,{},nullptr);
        check(first.at("payload").at("recipients").size()==1 && first.dump().find("ПРИВАТНЫЙ")==std::string::npos);
        token.read(first,[&](const Json& value) { check(value==contents); });
        Bytes key(32,42); const auto sealed=token.seal_session(key);
        check(sealed.dump().find("rsa")==std::string::npos);
        token.lock(); Token restored(root,sealed,key);
        restored.read(first,[&](const Json& value) { check(value==contents); });
        auto corrupted=first; corrupted["payload"]["owner"]=std::string(32,'b');
        denied([&] { restored.read(corrupted,[](const Json&) {}); });
        auto doc=contents; doc["positions"]=16; const auto second=restored.edit(first,doc);
        restored.accept({first,second});
        denied([&] { restored.read(first,[](const Json&) {}); });
        restored.read(second,[&](const Json& value) { check(value==doc); });
        Bytes incorrect(32,43); denied([&] { Token bad(root,sealed,incorrect); });
        Json auxiliary; std::ifstream(root/".digital-examen-token/auxiliary.json")>>auxiliary;
        check(auxiliary.at("public_key")!=card.at("identity").at("signing_key"));
        check(auxiliary.at("public_key")!=card.at("identity").at("encryption_key"));
        std::string keep; std::ifstream(root/"keep.txt")>>keep; check(keep=="keep");
        std::filesystem::rename(root/".digital-examen-token",root/"removed"); check(!restored.present());
        denied([&] { restored.read(second,[](const Json&) {}); });
        std::filesystem::rename(root/"removed",root/".digital-examen-token"); restored.reattach(root);
        restored.read(second,[&](const Json& value) { check(value==doc); });
        auto header_path=root/".digital-examen-token/token.json"; Json header; std::ifstream(header_path)>>header; header["card"]["identity"]["user_id"]="18"; std::ofstream(header_path)<<header.dump();
        check(!restored.present()); denied([&] { Token bad(root,password); });
        denied([&] { Token::provision(root,std::string(32,'b'),"18",std::string(32,'c')); });
        Token::provision(root,std::string(32,'b'),"18",id);
        std::string long_password; for (int i=0;i<20;++i) long_password+="Длинная фраза 7391 ";
        const auto replacement=Token::activate(root,long_password,"18");
        check(replacement.at("identity").at("token_id")!=card.at("identity").at("token_id"));
        check(replacement.at("identity").at("encryption_key")!=card.at("identity").at("encryption_key"));
        check(replacement.at("identity").at("signing_key")!=card.at("identity").at("signing_key"));
        std::cout<<"personal token tests passed\n";
    } catch (const std::exception& error) { std::cerr<<error.what()<<'\n'; return 1; }
}
