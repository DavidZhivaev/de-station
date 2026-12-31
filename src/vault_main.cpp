#include "protected_bank.hpp"
#include <systemd/sd-bus.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <linux/keyctl.h>
#include <unistd.h>
#include <poll.h>
#include <atomic>
#include <chrono>
#include <map>
#include <iostream>
#include <iomanip>
#include <ctime>
#include <sstream>
#include <openssl/rand.h>

namespace {
using namespace de::vault;
void clear(Json& value) {
    if (value.is_string()) { auto& text=value.get_ref<std::string&>(); OPENSSL_cleanse(text.data(),text.size()); }
    else if (value.is_structured()) for (auto& item:value) clear(item);
    value.clear();
}
void audit(const std::string& token,const std::string& owner,const std::string& actor,const char* operation) {
    char hostname[256]{}; gethostname(hostname,sizeof(hostname)-1); const auto now=std::time(nullptr); std::tm utc{}; gmtime_r(&now,&utc); std::ostringstream date; date<<std::put_time(&utc,"%FT%TZ");
    std::clog<<Json{{"token_id",token},{"owner_id",owner},{"actor_id",actor},{"station",hash(hostname).substr(0,32)},{"time",date.str()},{"operation",operation}}.dump()<<std::endl;
}
struct Secret { Json value; ~Secret() { clear(value); } };
struct Login {
    sd_bus* bus=nullptr; std::string path;
    explicit Login(const std::string& session) {
        if (sd_bus_open_system(&bus)<0) throw std::runtime_error("Недоступен logind");
        sd_bus_message* reply=nullptr;
        if (sd_bus_call_method(bus,"org.freedesktop.login1","/org/freedesktop/login1","org.freedesktop.login1.Manager","GetSession",nullptr,&reply,"s",session.c_str())<0) throw std::runtime_error("Сеанс ОС не найден");
        const char* object=nullptr; if (sd_bus_message_read(reply,"o",&object)<0 || !object) throw std::runtime_error("Неверный сеанс ОС"); path=object; sd_bus_message_unref(reply);
        if (sd_bus_get_property(bus,"org.freedesktop.login1",path.c_str(),"org.freedesktop.login1.Session","User",nullptr,&reply,"(uo)")<0) throw std::runtime_error("Владелец сеанса неизвестен");
        uint32_t uid=0; const char* user_path=nullptr;
        if (sd_bus_message_read(reply,"(uo)",&uid,&user_path)<0 || uid!=getuid()) throw std::runtime_error("Чужой сеанс ОС"); sd_bus_message_unref(reply);
    }
    ~Login() { sd_bus_unref(bus); }
    bool allowed() {
        int locked=1,active=0; char* state=nullptr;
        const auto property=[&](const char* name,char type,void* out) { return sd_bus_get_property_trivial(bus,"org.freedesktop.login1",path.c_str(),"org.freedesktop.login1.Session",name,nullptr,type,out)>=0; };
        if (!property("LockedHint",'b',&locked) || !property("Active",'b',&active)) return false;
        if (sd_bus_get_property_string(bus,"org.freedesktop.login1",path.c_str(),"org.freedesktop.login1.Session","State",nullptr,&state)<0) return false;
        const bool ok=!locked && active && std::string(state)=="active"; free(state); return ok;
    }
};
std::string read_request(int fd) {
    std::string input; char buffer[8192];
    while (input.size()<96*1024*1024) {
        pollfd waiting{fd,POLLIN,0}; if (poll(&waiting,1,10000)<=0) break;
        const auto n=read(fd,buffer,sizeof(buffer)); if (n<=0) break;
        input.append(buffer,static_cast<size_t>(n)); OPENSSL_cleanse(buffer,sizeof(buffer));
        if (input.back()=='\n') return input;
    }
    if (!input.empty()) OPENSSL_cleanse(input.data(),input.size()); throw std::runtime_error("Неверный запрос");
}
}
int main() {
    using namespace de::vault;
    try {
        protect_process();
        const char* runtime=getenv("XDG_RUNTIME_DIR"), *session=getenv("DE_VAULT_SESSION");
        if (!runtime || !session) throw std::runtime_error("Нет сеанса ОС");
        const std::string session_id=session; if (session_id.empty() || session_id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")!=std::string::npos) throw std::runtime_error("Неверный сеанс ОС");
        const auto socket_path=std::string(runtime)+"/de-station-vault-"+session_id+".sock";
        Login login(session_id); umask(0077);
        const int server=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0); if (server<0) throw std::runtime_error("Нет сокета");
        sockaddr_un address{}; address.sun_family=AF_UNIX; if (socket_path.size()>=sizeof(address.sun_path)) throw std::runtime_error("Неверный путь сокета");
        std::copy(socket_path.begin(),socket_path.end(),address.sun_path); unlink(socket_path.c_str());
        if (bind(server,reinterpret_cast<sockaddr*>(&address),sizeof(address))!=0 || listen(server,8)!=0) throw std::runtime_error("Не удалось запустить защищённый компонент");
        const long keyring=syscall(SYS_add_key,"keyring",("de-station-"+session_id).c_str(),nullptr,0,KEY_SPEC_SESSION_KEYRING);
        if (keyring>0) syscall(SYS_keyctl,KEYCTL_SET_TIMEOUT,keyring,60);
        if (keyring<0) throw std::runtime_error("Защищённое хранилище сеанса недоступно");
        struct Saved { Json sealed; long key; };
        std::map<std::string,Saved> tokens; std::string actor;
        std::map<std::string,std::pair<int,std::chrono::steady_clock::time_point>> attempts;
        std::atomic<bool> allowed{false}; std::atomic<unsigned long> epoch{0};
        std::jthread watcher([&](std::stop_token stop) {
            Login monitor(session_id); bool previous=false;
            while (!stop.stop_requested()) {
                bool current=false; try { current=monitor.allowed(); } catch (...) {}
                allowed=current; if (!current && previous) ++epoch; previous=current;
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        });
        unsigned long seen_epoch=0;
        while (true) {
            syscall(SYS_keyctl,KEYCTL_SET_TIMEOUT,keyring,60);
            if (seen_epoch!=epoch || !allowed) { for (const auto& [id,saved]:tokens) audit(id,actor,actor,"session-locked"); tokens.clear(); syscall(SYS_keyctl,KEYCTL_CLEAR,keyring); seen_epoch=epoch; }
            pollfd waiting{server,POLLIN,0}; if (poll(&waiting,1,100)<=0) continue;
            const int client=accept4(server,nullptr,nullptr,SOCK_CLOEXEC); if (client<0) continue;
            ucred peer{}; socklen_t size=sizeof(peer); if (getsockopt(client,SOL_SOCKET,SO_PEERCRED,&peer,&size)!=0 || peer.uid!=getuid()) { close(client); continue; }
            Json response;
            try {
                auto input=read_request(client); Secret command{Json::parse(input)}; OPENSSL_cleanse(input.data(),input.size()); input.clear();
                const auto& request=command.value; const auto operation=request.at("operation").get<std::string>();
                const auto user=request.value("user_id",std::string());
                if (operation=="reset" || (!actor.empty() && actor!=user)) { for (const auto& [id,saved]:tokens) audit(id,actor,user,"identity-reset"); tokens.clear(); syscall(SYS_keyctl,KEYCTL_CLEAR,keyring); }
                actor=user; Json result=Json::object(); const auto started_epoch=epoch.load();
                if (operation!="reset" && operation!="bind") {
                    if (!allowed || !login.allowed()) throw std::runtime_error("Сеанс ОС заблокирован");
                    const auto root=request.at("root").get<std::string>();
                    if (!usb_mount(root)) throw std::runtime_error("Токен не подключён к USB");
                    const auto id=request.at("token_id").get<std::string>();
                    if (operation=="provision") result=Token::provision(root,id,request.at("owner_id"),request.value("retired_id",std::string()));
                    else if (operation=="lock") { if (tokens.contains(id)) { syscall(SYS_keyctl,KEYCTL_UNLINK,tokens.at(id).key,keyring); tokens.erase(id); } }
                    else {
                        if (operation=="activate" || operation=="unlock") {
                            auto& attempt=attempts[id]; if (std::chrono::steady_clock::now()<attempt.second) throw std::runtime_error("Подождите перед повторной попыткой");
                            try {
                                if (operation=="activate") Token::activate(root,request.at("password"),user);
                                auto token=std::make_unique<Token>(root,request.at("password"));
                                const auto card=token->public_identity(); if (card.at("identity").at("token_id")!=id || card.at("identity").at("user_id")!=user) throw std::runtime_error("Токен принадлежит другому сотруднику");
                                Bytes key(32); if (RAND_bytes(key.data(),32)!=1) throw std::runtime_error("Нет случайных данных");
                                const auto saved_key=syscall(SYS_add_key,"user",id.c_str(),key.data(),key.size(),keyring);
                                if (saved_key<0) throw std::runtime_error("Хранилище сеанса недоступно");
                                tokens[id]={token->seal_session(key),saved_key}; attempts.erase(id);
                            } catch (...) { ++attempt.first; attempt.second=std::chrono::steady_clock::now()+std::chrono::seconds(std::min(60,1<<std::min(attempt.first,6))); throw; }
                        }
                        auto found=tokens.find(id);
                        if (found==tokens.end()) { if (operation=="status") result={{"unlocked",false}}; else throw std::runtime_error("Введите пароль токена"); }
                        else {
                            Bytes session_key(32);
                            if (syscall(SYS_keyctl,KEYCTL_READ,found->second.key,session_key.data(),session_key.size())!=32) { tokens.erase(found); throw std::runtime_error("Введите пароль токена"); }
                            std::unique_ptr<Token> opened;
                            try { opened=std::make_unique<Token>(root,found->second.sealed,session_key); } catch (...) { syscall(SYS_keyctl,KEYCTL_UNLINK,found->second.key,keyring); tokens.erase(found); throw; }
                            auto& token=*opened;
                            const auto card=token.public_identity(); if (card.at("identity").at("user_id")!=user) throw std::runtime_error("Токен принадлежит другому сотруднику");
                            if (operation=="status" || operation=="unlock" || operation=="activate") result={{"unlocked",true},{"card",card}};
                            else if (operation=="prove") result=token.prove(request.at("challenge"));
                            else if (operation=="sign") result=token.sign_action(request.at("payload"));
                            else if (operation=="create-bank") result=token.create_bank(request.at("contents"),{},nullptr);
                            else if (operation=="metadata") {
                                const auto& revision=request.at("revision");
                                token.read(revision,[&](const Json& document) { result={{"name",document.at("name")},{"subject",document.at("subject")},{"parallel",document.at("parallel")},{"positions",document.at("positions")}}; });
                            } else throw std::runtime_error("Неизвестная операция");
                            found->second.sealed=token.seal_session(session_key);
                        }
                    }
                }
                if (operation!="reset" && (started_epoch!=epoch || !allowed || !login.allowed())) { clear(result); tokens.clear(); throw std::runtime_error("Сеанс ОС заблокирован"); }
                response={{"ok",true},{"result",result}}; clear(result);
            } catch (const Json::exception&) { response={{"ok",false},{"error","Токен повреждён. Передайте его ответственному сотруднику"}};
            } catch (const std::exception& error) { response={{"ok",false},{"error",error.what()}}; }
            auto output=response.dump()+"\n"; size_t written=0;
            while (written<output.size()) { const auto n=send(client,output.data()+written,output.size()-written,MSG_NOSIGNAL); if (n<=0) break; written+=static_cast<size_t>(n); }
            OPENSSL_cleanse(output.data(),output.size()); clear(response); close(client);
        }
    } catch (const std::exception& error) { std::cerr<<error.what()<<'\n'; return 1; }
}
