#include "station.hpp"

#include <fstream>
#include <array>
#include <cstdlib>
#include <iostream>
#include <iomanip>
#include <random>
#include <sstream>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

namespace de {
static Path registry() {
    const auto* state = std::getenv("XDG_STATE_HOME");
    if (state && *state) return Path(state) / "de-station" / "sessions";
    const auto* home = std::getenv("HOME");
    if (!home || !*home) throw std::runtime_error("Не задан домашний каталог");
    return Path(home) / ".local" / "state" / "de-station" / "sessions";
}

void register_session(const Path& directory) {
    const auto path = registry();
    ensure_directory(path);
    std::filesystem::permissions(path,std::filesystem::perms::owner_all);
    const auto absolute = std::filesystem::canonical(directory).string();
    write_json(path / (digest(absolute) + ".json"),{{"directory",absolute}});
}

void recover_sessions() {
    const auto root = registry();
    if (!std::filesystem::exists(root)) return;
    for (const auto& entry : std::filesystem::directory_iterator(root)) {
        if (entry.path().extension() != ".json") continue;
        try {
            const Path directory = read_json(entry.path()).at("directory").get<std::string>();
            if (!std::filesystem::exists(directory)) { std::filesystem::remove(entry.path()); continue; }
            const auto attempt = directory / "attempt.json";
            if (!std::filesystem::exists(attempt)) continue;
            const auto status = read_json(attempt).value("status","");
            if (status != "delivered") continue;
            const int fd = ::open((directory / ".lock").c_str(),O_CREAT|O_RDWR,0600);
            if (fd < 0) continue;
            if (flock(fd,LOCK_EX|LOCK_NB) == 0) {
                try { cleanup_session(directory); std::filesystem::remove(entry.path()); }
                catch (...) { flock(fd,LOCK_UN); ::close(fd); throw; }
                flock(fd,LOCK_UN);
            }
            ::close(fd);
        } catch (const std::exception&) { std::cerr << "Очистка подтверждённого сеанса будет повторена при следующем запуске\n"; }
    }
}

Json pending_sessions() {
    Json result = Json::array();
    if (!std::filesystem::exists(registry())) return result;
    for (const auto& entry : std::filesystem::directory_iterator(registry())) {
        if (entry.path().extension() != ".json") continue;
        try {
            const Path directory = read_json(entry.path()).at("directory").get<std::string>();
            if (!std::filesystem::exists(directory)) continue;
            if (std::filesystem::exists(directory / "attempt.json")) {
                const auto attempt = read_json(directory / "attempt.json");
                if (attempt.value("status","") != "delivered") result.push_back({{"directory",directory.string()},{"type","delivery"},{"status",attempt.value("status","")},{"work_id",attempt.value("work_id","")}});
            } else if (std::filesystem::exists(directory / ".managed.json")) {
                const auto managed = read_json(directory / ".managed.json");
                result.push_back({{"directory",directory.string()},{"type","processing"},{"work_id",managed.value("work_id","")},{"remaining_pages",managed.value("remaining_pages",0)}});
            } else if (std::filesystem::exists(directory / "acquisition.json")) {
                const auto acquisition = read_json(directory / "acquisition.json");
                if (acquisition.value("status","") != "delivered" && !acquisition.value("files",Json::array()).empty())
                    result.push_back({{"directory",directory.string()},{"type","acquisition"},{"status",acquisition.value("status","")}});
            }
        } catch (const std::exception&) { result.push_back({{"registry",entry.path().string()},{"status","journal_unreadable"}}); }
    }
    return result;
}

static std::string batch_id() {
    std::random_device random;
    std::array<unsigned char,16> bytes{};
    for (auto& value : bytes) value = static_cast<unsigned char>(random());
    bytes[6] = static_cast<unsigned char>((bytes[6]&15)|64);
    bytes[8] = static_cast<unsigned char>((bytes[8]&63)|128);
    std::ostringstream result;
    for (size_t i = 0; i < bytes.size(); ++i) {
        if (i == 4 || i == 6 || i == 8 || i == 10) result << '-';
        result << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(bytes[i]);
    }
    return result.str();
}

static void verify_receipt(const Json& response, const Json& item, const std::string& work) {
    if (response.value("batch_id","") != item.at("id").get<std::string>() || response.value("work_id","") != work ||
        response.value("phase","") != item.at("phase").get<std::string>() || response.value("request_sha256","") != item.at("sha256").get<std::string>())
        throw std::runtime_error("Квитанция сервера не совпала с отправленным пакетом");
    if (response.value("status","") != "committed" && response.value("status","") != "review")
        throw std::runtime_error("Сервер ещё не подтвердил сохранение пакета");
    for (const auto& file : response.at("files"))
        if (file.value("sha256","").size() != 64 || file.value("bytes",0ULL) == 0)
            throw std::runtime_error("Неполная квитанция сохранённых файлов");
    if (response.at("status") == "committed") {
        const auto actual = response.at("response").value("processed",0ULL);
        if (item.contains("expected_processed") && actual != item.at("expected_processed").get<unsigned long long>()) throw std::runtime_error("Сервер принял не все результаты пакета");
        std::map<std::string,std::string> files;
        for (const auto& file : response.at("files")) files[file.at("path")] = file.at("sha256");
        const auto expected = item.value("expected_files",Json::object());
        for (auto it = expected.begin(); it != expected.end(); ++it)
            if (!files.contains(it.key()) || files.at(it.key()) != it.value().get<std::string>()) throw std::runtime_error("Хеш сохранённого PDF не совпал с отправленным");
    }

}

Json cleanup_session(const Path& directory) {
    const auto attempt_path = directory / "attempt.json";
    auto attempt = read_json(attempt_path);
    if (attempt.value("status","") == "delivered") return {{"status","delivered"}};
    if (attempt.value("status","") != "cleanup_pending") throw std::runtime_error("Очистка запрещена до подтверждения сервера");
    if (!std::filesystem::exists(directory / ".managed.json") || read_json(directory / ".managed.json").value("application","") != "de-station")
        throw std::runtime_error("Каталог не принадлежит станции");
    for (const auto& item : attempt.at("batches")) {
        verify_receipt(item.at("receipt"),item,attempt.at("work_id"));
        if (item.at("receipt").at("status") != "committed") throw std::runtime_error("Пакет требует проверки; сканы сохранены");
    }
    if (attempt.at("batches").empty()) throw std::runtime_error("Нет подтверждённых пакетов");
    for (const auto& source : attempt.value("sources",Json::array())) {
        const Path file = source.at("path").get<std::string>();
        const auto journal_path = file.parent_path() / "acquisition.json";
        if (!std::filesystem::exists(journal_path)) continue;
        int fd = ::open((file.parent_path() / ".lock").c_str(),O_CREAT|O_RDWR,0600);
        if (fd < 0) throw std::runtime_error("Не удалось открыть журнал исходных сканов");
        std::unique_ptr<int,std::function<void(int*)>> guard(&fd,[](int* value){flock(*value,LOCK_UN); ::close(*value);});
        if (flock(fd,LOCK_EX|LOCK_NB) != 0) throw std::runtime_error("Исходные сканы ещё используются; очистка будет повторена");
        auto journal = read_json(journal_path);
        if (journal.value("application","") != "de-station") continue;
        if (std::filesystem::exists(file) && file_digest(file) != source.at("sha256").get<std::string>()) continue;
        auto& files = journal["files"];
        bool listed = false;
        for (const auto& name : files) if (std::filesystem::weakly_canonical(name.get<std::string>()) == std::filesystem::weakly_canonical(file)) listed = true;
        if (!listed) continue;
        std::filesystem::remove(file);
        for (auto it = files.begin(); it != files.end();) { if (std::filesystem::weakly_canonical(it->get<std::string>()) == std::filesystem::weakly_canonical(file)) it = files.erase(it); else ++it; }
        journal["status"] = files.empty() ? "delivered" : journal.value("status", "partial");
        write_json(journal_path,journal);
    }
    if (attempt.contains("sent_stems")) {
        const auto sent = attempt.at("sent_stems").get<std::set<std::string>>();
        auto manifest = read_json(directory/"session.json");
        auto done = std::filesystem::exists(directory/"completed.json") ?
            read_json(directory/"completed.json").get<std::set<std::string>>() : std::set<std::string>{};
        Json keep = Json::array();
        for (const auto& record : manifest.at("pages"))
            if (!sent.contains(record.at("stem").get<std::string>())) keep.push_back(record);
        if (keep.empty()) throw std::runtime_error("Нет данных оставшейся части сеанса");
        for (const auto& key : attempt.at("sent_rows")) done.insert(key.get<std::string>());
        for (const auto& stem : sent) {
            if (stem.size() != 64 || stem.find_first_not_of("0123456789abcdef") != std::string::npos)
                throw std::runtime_error("Неверный ключ страницы");
            done.insert(stem);
        }
        write_json(directory/"completed.json",done);
        for (const auto* folder : {"original","aligned","pages","overrides","pending","baseline"})
            if (std::filesystem::is_symlink(directory/folder)) throw std::runtime_error("Нельзя очищать ссылку");
        for (const auto& record : manifest.at("pages")) {
            if (!sent.contains(record.at("stem").get<std::string>())) continue;
            const auto& id = record.at("identity");
            const auto code = id.value("code",""), type = id.value("type","");
            if (decimal(code,13) && type.size() == 5 && type.find('/') == std::string::npos)
                std::filesystem::remove(directory / "baseline" / (code+"-"+type+".png"));
        }
        for (const auto& stem : sent) {
            for (const auto* folder : {"original","aligned","preview"}) std::filesystem::remove(directory/folder/(stem+".png"));
            for (const auto* folder : {"pages","overrides"}) std::filesystem::remove(directory/folder/(stem+".json"));
        }
        manifest["pages"] = std::move(keep);
        manifest["ready"] = false;
        manifest["status"] = "partial";
        Json decisions = Json::object();
        const auto& linking = manifest.at("linking");
        for (const auto& record : manifest.at("pages")) {
            const auto code = record.at("identity").value("code","");
            if (linking.contains("decisions") && linking.at("decisions").contains(code))
                decisions[code] = linking.at("decisions").at(code);
        }
        manifest["linking"] = {{"chains",Json::array()},{"decisions",decisions},{"problems",Json::array()},{"ready",false}};
        manifest["protocol"] = {{"links",Json::object()},{"problems",Json::array()},{"absent",Json::array()}};
        write_json(directory/"session.json",manifest);
        auto managed = read_json(directory/".managed.json");
        managed["work_id"] = manifest.at("work_id");
        managed["remaining_pages"] = manifest.at("pages").size();
        write_json(directory/".managed.json",managed);
        std::filesystem::remove_all(directory/"pending");
        std::filesystem::remove(directory/"outbox.json");
        std::filesystem::remove(attempt_path);
        return {{"status","partial"},{"ready",false},{"remaining",manifest.at("pages").size()},{"removed",sent.size()}};
    }
    for (const auto* folder : {"original","aligned","baseline","pages","pending","overrides"}) {
        const auto path = directory / folder;
        if (std::filesystem::is_symlink(path)) throw std::runtime_error("Нельзя очищать ссылку вместо каталога сеанса");
        std::filesystem::remove_all(path);
    }
    for (const auto* name : {"outbox.json","session.json","state.json","grading.json","corrections.json","completed.json"}) std::filesystem::remove(directory / name);
    const auto count = attempt.at("batches").size();
    write_json(directory/".managed.json",{{"application","de-station"},{"status","delivered"}});
    write_json(attempt_path,{{"status","delivered"},{"batch_count",count}});
    return {{"status","delivered"},{"batches",count},{"scans_removed",true}};
}

Json deliver_session(const Path& directory, Backend& connection) {
    struct Lock {
        int fd;
        explicit Lock(const Path& path) : fd(::open(path.c_str(),O_CREAT|O_RDWR,0600)) {
            if (fd < 0) throw std::runtime_error("Не удалось открыть журнал отправки");
            if (flock(fd,LOCK_EX|LOCK_NB) != 0) { ::close(fd); fd = -1; throw std::runtime_error("Сеанс уже отправляется"); }
        }
        ~Lock() { if (fd >= 0) { flock(fd,LOCK_UN); ::close(fd); } }
    } lock(directory / ".lock");
    const auto attempt_path = directory / "attempt.json";
    Json attempt;
    if (std::filesystem::exists(attempt_path)) {
        attempt = read_json(attempt_path);
        const auto status = attempt.value("status","");
        if (status == "delivered") return cleanup_session(directory);
        if (status == "cleanup_pending") {
            const auto work = attempt.at("work_id").get<std::string>();
            for (auto& item : attempt.at("batches")) {
                const auto response = connection.request("GET","/works/" + work + "/station/batches/" + item.at("id").get<std::string>());
                verify_receipt(response,item,work);
                if (response.at("status") != "committed") throw std::runtime_error("Очистка ожидает подтверждения сервера");
                item["receipt"] = response;
            }
            write_json(attempt_path,attempt);
            return cleanup_session(directory);
        }
        if (!attempt.contains("batches")) throw std::runtime_error("Старый журнал отправки требует сверки с сервером");
    } else {
        const auto outbox = read_json(directory / "outbox.json");
        if (!outbox.at("ready").get<bool>()) return {{"ready",false},{"problems",outbox.at("problems")}};
        if (file_digest(directory / "session.json") != outbox.value("session_sha256","")) throw std::runtime_error("Сеанс изменился после подготовки; подготовьте пакет заново");
        attempt = {{"work_id",outbox.at("work_id")},{"status","prepared"},{"batches",Json::array()},{"sources",Json::array()}};
        const auto session = read_json(directory / "session.json");
        const auto acquisition = Path(session.at("input").get<std::string>())/"acquisition.json";
        if (std::filesystem::exists(acquisition) && (file_digest(acquisition) != session.value("acquisition_sha256","") ||
            read_json(acquisition).value("status","") != "complete")) return {{"ready",false},{"status","waiting_for_scanner"}};
        if (!outbox.contains("sent_stems")) throw std::runtime_error("Повторите подготовку пакета");
        const auto sent = outbox.at("sent_stems").get<std::set<std::string>>();
        if (sent.empty()) throw std::runtime_error("Нет готовых страниц");
        std::set<std::string> sources, retained;
        for (const auto& page : session.at("pages"))
            if (!sent.contains(page.at("stem").get<std::string>())) retained.insert(page.at("source").get<std::string>());
        if (!retained.empty()) {
            attempt["sent_stems"] = sent;
            attempt["sent_rows"] = outbox.at("sent_rows");
        }
        for (const auto& page : session.at("pages")) {
            const auto source = page.at("source").get<std::string>();
            if (retained.contains(source)) continue;
            if (sources.insert(source).second) attempt["sources"].push_back({{"path",source},{"sha256",page.at("source_sha256")}});
        }
        const auto add = [&](const std::string& phase, const Json& payload) {
            auto body = payload;
            Json files = Json::object();
            for (auto& entry : body["entries"]) if (entry.contains("scan_pdf_base64")) {
                if (!entry.contains("_scan_sha256")) throw std::runtime_error("Нет контрольного хеша PDF; подготовьте пакет заново");
                files[entry.at("titul_code").get<std::string>() + ".pdf"] = entry.at("_scan_sha256");
                entry.erase("_scan_sha256");
            }
            const auto bytes = body.dump();
            if (bytes.size() > 90*1024*1024) throw std::runtime_error("Одна связка превышает 90 МБ; сканы сохранены");
            const auto id = batch_id();
            write_bytes(directory / "pending" / (id + ".json"),bytes);
            attempt["batches"].push_back({{"id",id},{"phase",phase},{"sha256",digest(bytes)},{"status","pending"},{"expected_files",files},{"expected_processed",body.at("entries").size() + body.value("annotations",Json::object()).size()}});
        };
        std::map<std::string,Json> protocols;
        std::map<std::string,std::vector<Json>> groups;
        for (auto entry : outbox.at("first").at("entries")) {
            if (entry.value("kind","") == "protocol") protocols[entry.at("titul_code")] = entry;
            else { const auto group = entry.value("protocol_code",""); entry.erase("protocol_code"); groups[group].push_back(std::move(entry)); }
        }
        for (const auto& [code,protocol] : protocols) if (!groups.contains(code)) groups[code] = {};
        for (const auto& [code,entries] : groups) {
            Json payload{{"entries",Json::array()},{"native_single_round",outbox.value("native_single_round",false)}};
            if (!code.empty()) {
                if (!protocols.contains(code)) throw std::runtime_error("Нет протокола для пакета");
                payload["entries"].push_back(protocols.at(code));
            }
            size_t size = payload.dump().size();
            const size_t base = payload.at("entries").size();
            for (const auto& entry : entries) {
                const auto bytes = entry.dump().size();
                if (size+bytes > 32*1024*1024 && payload.at("entries").size() > base) {
                    add("first",payload); payload["entries"] = Json::array();
                    if (!code.empty()) payload["entries"].push_back(protocols.at(code));
                    size = payload.dump().size();
                }
                payload["entries"].push_back(entry); size += bytes+1;
            }
            if (!payload.at("entries").empty()) add("first",payload);
        }
        if (!outbox.at("second").at("entries").empty())
            add("second",{{"entries",outbox.at("second").at("entries")},{"annotations",Json::object()}});
        Json second{{"entries",Json::array()},{"annotations",Json::object()}};
        size_t size = 0;
        for (auto it = outbox.at("second").at("annotations").begin(); it != outbox.at("second").at("annotations").end(); ++it) {
            const auto bytes = it.value().dump().size();
            if (size+bytes > 32*1024*1024 && size) { add("second",second); second = {{"entries",Json::array()},{"annotations",Json::object()}}; size = 0; }
            second["annotations"][it.key()] = it.value(); size += bytes+it.key().size()+4;
        }
        if (!second.at("entries").empty() || !second.at("annotations").empty()) add("second",second);
        if (attempt.at("batches").empty()) throw std::runtime_error("Нет данных для передачи");
        write_json(attempt_path,attempt);
    }
    const auto work = attempt.at("work_id").get<std::string>();
    for (auto& item : attempt["batches"]) {
        if (item.value("status","") == "committed") continue;
        const auto path = "/works/" + work + "/station/batches/" + item.at("id").get<std::string>();
        Json response;
        bool found = false;
        try { response = connection.request("GET",path); found = true; }
        catch (const ApiError& error) { if (error.status != 404) throw; }
        if (!found) {
            const auto payload = read_json(directory / "pending" / (item.at("id").get<std::string>() + ".json"));
            if (digest(payload.dump()) != item.at("sha256").get<std::string>()) throw std::runtime_error("Изменились данные сохранённого пакета");
            if (item.at("phase") == "second" && !payload.at("entries").empty()) {
                const auto state = connection.request("GET","/works/" + work + "/scan-state");
                for (const auto& entry : payload.at("entries")) {
                    const auto code = entry.at("titul_code").get<std::string>();
                    const auto owner = state.value("sheet_codes",Json::object()).value(code,code);
                    const auto status = state.value("sheets",Json::object()).value(owner,"new");
                    if (status == "new" || status == "identifying" || status == "unidentified")
                        return {{"ready",false},{"status","awaiting_first_round"},{"code",code}};
                    if (status == "second") return {{"ready",false},{"status","grades_already_stored"},{"code",code}};
                }
            }
            item["status"] = "sending"; write_json(attempt_path,attempt);
            response = connection.request("POST",path + "/" + item.at("phase").get<std::string>(),payload);
        }
        verify_receipt(response,item,work);
        item["receipt"] = response; item["status"] = response.at("status");
        write_json(attempt_path,attempt);
        if (response.at("status") != "committed") return {{"status","review"},{"ready",false},{"response",response}};
    }
    attempt["status"] = "cleanup_pending"; write_json(attempt_path,attempt);
    return cleanup_session(directory);
}
}
