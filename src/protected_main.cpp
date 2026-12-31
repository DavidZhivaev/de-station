#include "protected_bank.hpp"
#include <iostream>
#include <openssl/crypto.h>
#include <unistd.h>

namespace {
void clear(de::vault::Json& value) {
    if (value.is_string()) { auto& text=value.get_ref<std::string&>(); OPENSSL_cleanse(text.data(),text.size()); }
    else if (value.is_structured()) for (auto& item : value) clear(item);
    value.clear();
}
struct Command { de::vault::Json value; ~Command() { clear(value); } };
}

int main() {
    using namespace de::vault;
    try { protect_process(); } catch (...) { std::cout << Json{{"ok",false},{"error","Защищённый процесс требует locked memory; открытие материалов запрещено"}}.dump() << std::endl; return 2; }
    std::unique_ptr<Session> session;
    std::string input;
    while (std::getline(std::cin,input)) {
        try {
            if (input.size()>96*1024*1024) throw std::runtime_error("limit");
            Command secret{Json::parse(input)}; auto& command=secret.value; OPENSSL_cleanse(input.data(),input.size()); input.clear();
            const auto operation=command.at("operation").get<std::string>(); Json result;
            if (operation=="create-token") {
                const auto root=command.at("root").get<std::string>(); if (!usb_mount(root)) throw std::runtime_error("usb");
                result=Token::create(root,command.at("password"),command.at("user_id"));
            } else if (operation=="unlock") {
                session.reset();
                const auto root=command.at("root").get<std::string>(); if (!usb_mount(root)) throw std::runtime_error("usb");
                auto token=std::make_unique<Token>(root,command.at("password")); result=token->public_identity();
                session=std::make_unique<Session>(std::move(token),std::chrono::seconds(command.value("idle_seconds",300)),[] { _exit(0); });
            } else if (operation=="lock") { if (session) session->lock(); _exit(0); }
            else {
                if (!session) throw std::runtime_error("locked");
                session->use([&](Token& token) {
                    if (operation=="trust") token.trust(command.at("card"),command.at("fingerprint"));
                    else if (operation=="anchor") token.anchor(command.at("bank_id"),command.at("version"),command.at("hash"),command.at("owner_fingerprint"));
                    else if (operation=="create-bank") result=token.create_bank(command.at("contents"),command.at("editors").get<std::vector<Json>>(),command.at("recovery"));
                    else if (operation=="edit") result=token.edit(command.at("revision"),command.at("contents"));
                    else if (operation=="resolve") result=token.resolve(command.at("history").get<std::vector<Json>>(),command.at("branch"),command.at("contents"));
                    else if (operation=="change-access") result=token.change_access(command.at("revision"),command.at("recipients").get<std::vector<Json>>(),command.at("change"),command.value("new_owner",""));
                    else if (operation=="accept") token.accept(command.at("history").get<std::vector<Json>>());
                    else if (operation=="check-access") token.read(command.at("revision"),[&](const Json&) { result={{"accessible",true}}; });
                    else throw std::runtime_error("operation");
                });
            }
            clear(command); std::cout << Json{{"ok",true},{"result",result}}.dump() << std::endl;
        } catch (...) { if (!input.empty()) OPENSSL_cleanse(input.data(),input.size()); input.clear(); std::cout << Json{{"ok",false},{"error","Защищённая операция отклонена"}}.dump() << std::endl; }
    }
    return 0;
}
