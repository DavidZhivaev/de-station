#include "protected_bank.hpp"
#include <iostream>
#include <filesystem>
#include <chrono>
#include <thread>
#include <fstream>

using namespace de::vault;
void check(bool value) { if (!value) throw std::runtime_error("protected regression"); }
template<class F> void denied(F action) { bool failed=false; try { action(); } catch (...) { failed=true; } check(failed); }
int main(int argc,char** argv) {
    try {
        const Json base={{"tasks",{{"a",{{"text","old"},{"answer","1"}}}}},{"name","bank"}};
        auto local=base, remote=base; local["tasks"]["a"]["text"]="new"; remote["tasks"]["a"]["answer"]="2";
        auto combined=merge(base,local,remote); check(combined.at("conflicts").empty() && combined.at("value").at("tasks").at("a").at("answer")=="2");
        remote["tasks"]["a"]["text"]="different"; check(!merge(base,local,remote).at("conflicts").empty());
        check(capture_protection(true)==CaptureProtection::unsupported);
        if (argc<2 || std::string(argv[1])=="--public") { std::cout << "protected public tests passed\n"; return 0; }
        protect_process();
        const auto root=std::filesystem::path(argv[1]); std::filesystem::create_directories(root);
        for (const auto* name : {"alice","bob","school"}) std::filesystem::create_directories(root/name);
        const std::string password="test-password-only-123456";
        const auto a=Token::create(root/"alice",password,"1"), b=Token::create(root/"bob",password,"2"), school=Token::create(root/"school",password,"3");
        denied([&] { Token bad(root/"alice","incorrect-password"); });
        Token alice(root/"alice",password), bob(root/"bob",password), recovery(root/"school",password);
        alice.trust(b,fingerprint(b.at("identity"))); alice.trust(school,fingerprint(school.at("identity")));
        bob.trust(a,fingerprint(a.at("identity"))); recovery.trust(a,fingerprint(a.at("identity"))); recovery.trust(b,fingerprint(b.at("identity")));
        denied([&] { alice.trust(b,std::string(64,'0')); });
        const Json document={{"name","PRIVATE BANK"},{"parallel",9},{"tasks",{{"a",{{"text","PRIVATE TASK"},{"solution","PRIVATE SOLUTION"},{"answer","42"},{"photos",Json::array({"PRIVATE PHOTO"})}}}}}};
        const auto first=alice.create_bank(document,{b},school); check(first.dump().find("PRIVATE")==std::string::npos);
        const auto bank=first.at("payload").at("bank_id").get<std::string>(); const auto owner=fingerprint(a.at("identity"));
        bob.anchor(bank,1,revision_hash(first),owner); recovery.anchor(bank,1,revision_hash(first),owner);
        bool readable=false; bob.read(first,[&](const Json& value) { readable=value==document; }); check(readable);
        auto changed=document; changed["tasks"]["a"]["answer"]="43";
        auto concurrent=document; concurrent["name"]="PRIVATE RENAMED"; const auto branch=alice.edit(first,concurrent);
        const auto second=bob.edit(first,changed); alice.accept({first,second});
        bool merged=false; alice.merge_edits({first,second},branch,[&](const Json& result) { merged=result.at("conflicts").empty() && result.at("value").at("name")=="PRIVATE RENAMED" && result.at("value").at("tasks").at("a").at("answer")=="43"; }); check(merged);
        const auto resolved=alice.resolve({first,second},branch,changed); check(resolved.at("payload").at("parents").size()==2);
        readable=false; alice.read(second,[&](const Json& value) { readable=value==changed; }); check(readable);
        denied([&] { alice.read(first,[](const Json&) {}); });
        auto corrupt=second; corrupt["payload"]["cipher"]["ciphertext"]="AAAA"; denied([&] { alice.accept({first,corrupt}); });
        recovery.accept({first,second});
        const auto restored=recovery.change_access(second,{{{"card",b},{"role","owner"}},{{"card",school},{"role","recovery"}}},"recover",b.at("identity").at("token_id"));
        check(restored.at("payload").at("epoch")==2); bob.accept({first,second,restored});
        readable=false; bob.read(restored,[&](const Json& value) { readable=value==changed; }); check(readable);
        readable=false; bob.read_version({first,second,restored},[&](const Json& value) { readable=value==document; }); check(readable);
        CipherOutbox queue(root/"outbox"); queue.enqueue(second);
        denied([&] { queue.flush([](const Json&) { return Json{{"hash",std::string(64,'0')}}; }); });
        const auto sent=queue.flush([](const Json& value) { return Json{{"hash",revision_hash(value)},{"conflict",true}}; }); check(sent.size()==1 && sent[0].at("conflict")==true);
        CipherOutbox ordered(root/"ordered"); ordered.enqueue(restored); ordered.enqueue(second); ordered.enqueue(first);
        int sequence=0; ordered.flush([&](const Json& value) { check(value.at("payload").at("version")==++sequence); return Json{{"hash",revision_hash(value)}}; }); check(sequence==3);
        auto plaintext=second; plaintext["payload"]["name"]="PRIVATE"; denied([&] { queue.enqueue(plaintext); });
        alice.accept({second,restored}); denied([&] { alice.read(restored,[](const Json&) {}); });
        {
            auto token=std::make_unique<Token>(root/"bob",password); auto* pointer=token.get();
            Session session(std::move(token),std::chrono::seconds(1));
            std::this_thread::sleep_for(std::chrono::milliseconds(400)); session.use([](Token&) {},false);
            std::this_thread::sleep_for(std::chrono::milliseconds(850)); denied([&] { session.use([](Token&) {}); }); check(!pointer->unlocked());
        }
        {
            auto token=std::make_unique<Token>(root/"school",password); auto* pointer=token.get(); Session session(std::move(token));
            std::filesystem::rename(root/"school/.digital-examen-token",root/"school/disconnected");
            std::this_thread::sleep_for(std::chrono::milliseconds(250)); denied([&] { session.use([](Token&) {}); }); check(!pointer->unlocked());
        }
        if (argc>2) { std::ofstream fixture(argv[2]); fixture << Json{{"cards",Json::array({a,b,school})},{"revisions",Json::array({first,second,restored})}}.dump(); }
        alice.lock(); check(!alice.unlocked()); std::filesystem::remove_all(root); std::cout << "token, envelopes, signatures, independent trust, history, rollback rejection, recovery, idle and removal passed\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
