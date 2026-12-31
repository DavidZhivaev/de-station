#include "station.hpp"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <thread>
#include <ctime>
#include <iomanip>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <charconv>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>

namespace {
using namespace de;

std::string environment(const char* name, const std::string& fallback = "") {
    const auto* value = std::getenv(name);
    return value ? value : fallback;
}

bool uuid(const std::string& text) {
    if (text.size() != 36) return false;
    for (size_t i = 0; i < text.size(); ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (text[i] != '-') return false; }
        else if (!std::isxdigit(static_cast<unsigned char>(text[i]))) return false;
    }
    return true;
}

std::string work_id(const std::string& value) {
    if (!uuid(value)) throw std::runtime_error("Нужен UUID работы");
    return value;
}

Path data_directory(const char* executable) {
    const auto custom = environment("DE_DATA");
    if (!custom.empty()) return custom;
    const auto binary = std::filesystem::canonical(executable).parent_path();
    for (const auto& folder : {binary / ".." / "data", binary / ".." / "share" / "de-station", Path("data")})
        if (std::filesystem::exists(folder / "geometry.json")) return std::filesystem::canonical(folder);
    throw std::runtime_error("Не найдены данные станции; задайте DE_DATA");
}

std::string backend_url() { return environment("DE_BACKEND", "https://ex.1580.ru/api"); }

int parameter(std::string_view text, int min, int max) {
    int value = 0;
    const auto parsed = std::from_chars(text.data(),text.data()+text.size(),value);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data()+text.size() || value < min || value > max)
        throw std::runtime_error("Число вне допустимого диапазона");
    return value;
}

Json read_auth(const Path& path) {
    const int fd = ::open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK|O_CLOEXEC);
    if (fd < 0) throw std::runtime_error("Не удалось открыть файл входа");
    std::unique_ptr<const int,std::function<void(const int*)>> guard(&fd,[](const int* f){::close(*f);});
    struct stat info{};
    if (fstat(fd,&info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != geteuid() ||
        (info.st_mode & 0077) != 0 || info.st_nlink != 1 || info.st_size > 65536)
        throw std::runtime_error("Файл входа должен принадлежать пользователю и иметь права 600");
    try { return read_json("/proc/self/fd/"+std::to_string(fd)); }
    catch (const Json::exception&) { throw std::runtime_error("Файл входа повреждён. Войдите заново"); }
}

void check_auth_deadline(const Path& path, const Json& stored) {
    if (!stored.contains("session_expires_at") || !stored.at("session_expires_at").is_string())
        throw std::runtime_error("Не указан срок действия входа. Войдите заново");
    const auto deadline = stored.at("session_expires_at").get<std::string>();
    std::tm parsed{};
    std::istringstream input(deadline.substr(0,19)); input >> std::get_time(&parsed,"%Y-%m-%dT%H:%M:%S");
    if (input.fail()) throw std::runtime_error("Неверный срок входа");
    if (std::time(nullptr) >= timegm(&parsed)) {
        std::filesystem::remove(path); throw std::runtime_error("Срок входа истёк; войдите снова");
    }
}

std::string token() {
    const auto direct = environment("DE_TOKEN");
    if (!direct.empty()) return direct;
    const auto path = environment("DE_AUTH");
    if (path.empty()) return "";
    const auto stored = read_auth(path);
    check_auth_deadline(path,stored);
    return stored.value("access_token", "");
}

Backend backend() {
    if (token().empty()) throw std::runtime_error("Нужен вход: задайте DE_AUTH или DE_TOKEN");
    return Backend(backend_url(), token());
}

Json automatic_scanner_options(Scanner& scanner, const std::string& device, const Path& data) {
    std::string name;
    for (const auto& entry : scanner.devices()) if (entry.at("name") == device)
        name = entry.at("vendor").get<std::string>() + " " + entry.at("model").get<std::string>();
    const auto catalog = read_json(data / "scanners.json");
    auto profile = scanner_profile(catalog, environment("DE_SCANNER_OS","rosa"), name);
    if (profile.empty()) for (const auto& system : catalog) {
        profile = scanner_profile(catalog, system.at("os"), name);
        if (!profile.empty()) break;
    }
    const auto descriptors = scanner.options(device);
    std::set<std::string> available;
    for (const auto& option : descriptors)
        if (option.at("active").get<bool>() && option.at("settable").get<bool>()) available.insert(option.at("name"));
    static const std::map<std::string,std::string> aliases{{"-x","br-x"},{"-y","br-y"},{"-l","tl-x"},{"-t","tl-y"}};
    Json options = Json::object();
    for (auto it = profile.begin(); it != profile.end(); ++it) {
        const auto key = aliases.contains(it.key()) ? aliases.at(it.key()) : it.key();
        if (available.contains(key) && key != "br-x" && key != "br-y" && key != "tl-x" && key != "tl-y" && key != "page-width" && key != "page-height") options[key] = it.value();
    }
    options.erase("source"); options.erase("mode"); options.erase("resolution");
    if (available.contains("resolution")) options["resolution"] = 300;
    for (const auto& option : descriptors) {
        const auto key = option.at("name").get<std::string>();
        if (!available.contains(key)) continue;
        if (key == "mode" && option.contains("values")) {
            bool chosen = false;
            for (const auto& desired : {"Gray","gray","Grayscale","True gray","true gray","Black & White","Lineart"}) {
                for (const auto& value : option.at("values")) if (value == desired) { options[key] = value; chosen = true; break; }
                if (chosen) break;
            }
        }
        if (key == "source" && option.contains("values")) {
            for (const auto& value : option.at("values")) {
                auto text = value.get<std::string>();
                std::transform(text.begin(),text.end(),text.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
                if (text.find("duplex") != std::string::npos) { options[key] = value; break; }
            }
        }
        if (key == "duplex" && option.at("type") == 0) options[key] = true;
    }
    return options;
}

void refresh_auth() {
    if (!environment("DE_TOKEN").empty() || environment("DE_AUTH").empty()) return;
    const auto path = Path(environment("DE_AUTH"));
    const auto lockfile = path.string()+".lock";
    const int fd = ::open(lockfile.c_str(),O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
    if (fd < 0) throw std::runtime_error("Не удалось открыть блокировку входа");
    std::unique_ptr<const int,std::function<void(const int*)>> guard(&fd,[](const int* f){::close(*f);});
    if (flock(fd,LOCK_EX|LOCK_NB) != 0) throw std::runtime_error("Уже выполняется обновление входа");
    auto stored = read_auth(path);
    check_auth_deadline(path,stored);
    Backend connection(backend_url(), "");
    Json updated;
    try {
        updated = connection.request("POST", "/auth/refresh", {{"refresh_token",stored.at("refresh_token")},
            {"access_token",stored.at("access_token")},{"device_fingerprint",stored.at("device_fingerprint")}});
    } catch (const ApiError& error) {
        if (error.status == 401 || error.status == 403) std::filesystem::remove(path);
        throw;
    }
    for (auto it = updated.begin(); it != updated.end(); ++it) stored[it.key()] = it.value();
    write_json(path, stored);
}

Json prepare(const Path& session, const Path& data, bool offline) {
    if (offline) return prepare_session(session,data);
    auto connection = backend();
    return prepare_session(session,data,&connection);
}

Json submit(const Path& session, const Path& data) {
    if (!std::filesystem::exists(session / "attempt.json")) {
        const auto prepared = prepare(session,data,false);
        if (!prepared.at("ready").get<bool>()) return prepared;
    }
    auto connection = backend();
    return deliver_session(session,connection);
}

std::string usb_text(const Path& file) {
    std::ifstream input(file);
    std::string text;
    std::getline(input,text);
    return text;
}

bool live_printer(const std::string& uri) {
    if (uri.starts_with("usb:") || uri.starts_with("hp:/usb/")) {
        const auto start = uri.find("serial=");
        std::string name = uri.substr(0,uri.find('?'));
        for (auto pos = name.find("%20"); pos != std::string::npos; pos = name.find("%20")) name.replace(pos,3," ");
        const Path root("/sys/bus/usb/devices");
        if (!std::filesystem::exists(root)) return false;
        for (const auto& entry : std::filesystem::directory_iterator(root)) {
            const auto serial = usb_text(entry.path()/"serial");
            const auto model = usb_text(entry.path()/"product");
            if (start != std::string::npos) {
                if (!serial.empty() && uri.substr(start+7,uri.find('&',start)-start-7) == serial) return true;
            } else if (!model.empty() && name.ends_with("/"+model)) return true;
        }
        return false;
    }
    if (uri.starts_with("ipp://localhost:") || uri.starts_with("ipp://127.0.0.1:")) {
        const auto part = uri.substr(uri.find(':',6)+1);
        const auto port = part.substr(0,part.find('/'));
        if (port.empty() || port.size()>5 || !decimal(port,port.size()) || std::stoi(port)>65535) return false;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(static_cast<uint16_t>(std::stoi(port)));
        const auto fd = socket(AF_INET,SOCK_STREAM|SOCK_CLOEXEC,0);
        if (fd < 0) return false;
        const bool live = connect(fd,reinterpret_cast<sockaddr*>(&address),sizeof(address)) == 0;
        close(fd);
        return live;
    }
    return uri.starts_with("ipp:") || uri.starts_with("ipps:") || uri.starts_with("socket:") ||
           uri.starts_with("lpd:") || uri.starts_with("dnssd:");
}

Json equipment(const std::string& kind) {
    const Path root = Path(environment("XDG_STATE_HOME",environment("HOME")+"/.local/state"))/"de-station";
    const auto path = root/(kind+".json");
    const auto old = std::filesystem::exists(path) ? read_json(path) : Json::object();
    Json available = Json::array();
    if (kind == "scanner") {
        for (const auto& item : Scanner().devices()) {
            const auto name = item.value("name","");
            const auto model = item.value("vendor","")+" "+item.value("model","");
            const auto pos = name.find("libusb:");
            auto key = name;
            if (pos != std::string::npos) {
                unsigned bus = 0, number = 0;
                if (std::sscanf(name.c_str()+pos,"libusb:%u:%u",&bus,&number) == 2 &&
                    std::filesystem::exists("/sys/bus/usb/devices")) {
                    for (const auto& d : std::filesystem::directory_iterator("/sys/bus/usb/devices")) {
                        if (usb_text(d.path()/"busnum") != std::to_string(bus) || usb_text(d.path()/"devnum") != std::to_string(number)) continue;
                        const auto serial = usb_text(d.path()/"serial");
                        key = model+":"+(serial.empty() ? d.path().filename().string() : serial);
                    }
                }
            }
            available.push_back({{"name",name},{"model",model},{"id",digest(key)},{"supports600",item.at("capability").value("supports600",false)}});
        }
    } else {
        std::set<std::string> seen;
        for (const auto& item : printers()) {
            const auto& opts = item.at("options");
            const auto uri = opts.value("device-uri","");
            const auto reasons = opts.value("printer-state-reasons","");
            if (opts.value("printer-state","") == "5" || opts.value("printer-is-accepting-jobs","") == "false" ||
                reasons.find("offline") != std::string::npos || !live_printer(uri) || !seen.insert(uri).second) continue;
            available.push_back({{"name",item.at("name")},{"id",digest(uri)}});
        }
    }
    auto preferred = old.value("preferred","");
    const auto previous = old.value("available",Json::array());
    auto events = old.value("events",Json::array());
    for (const auto& item : available) {
        if (std::none_of(previous.begin(),previous.end(),[&](const Json& d){return d.at("id") == item.at("id");}))
            events.push_back({{"event","connected"},{"id",item.at("id")},{"time",std::time(nullptr)}});
    }
    for (const auto& item : previous) {
        const auto present = std::any_of(available.begin(),available.end(),[&](const Json& d){return d.at("id") == item.at("id");});
        if (!present) events.push_back({{"event","disconnected"},{"id",item.at("id")},{"time",std::time(nullptr)}});
        const auto id = item.at("id").get<std::string>();
        if (!present && id == old.value("id","") && (preferred.empty() || preferred == id)) preferred = id;
    }
    auto report = device_selection(available,preferred);
    if (kind == "scanner") {
        report["supports600"] = false;
        for (const auto& item : available) if (item.at("name") == report.value("selected",""))
            report["supports600"] = item.value("supports600",false);
    }
    if (preferred.empty()) preferred = report.value("id","");
    report["preferred"] = preferred;
    while (events.size() > 32) events.erase(events.begin());
    report["events"] = events;
    if (old.contains("changed_at")) report["changed_at"] = old.at("changed_at");
    if (report != old) {
        report["changed_at"] = std::time(nullptr);
        write_json(path,report);
    }
    return report;
}

std::string selected_device(const std::string& kind) {
    const auto result = equipment(kind);
    if (!result.contains("selected")) throw std::runtime_error((result.at("status") == "multiple" ?
        "Несколько подходящих устройств: " : "Нет подходящего устройства: ")+kind+" "+result.at("available").dump());
    return result.at("selected");
}

void help() {
    std::cout << "de-station — обработка экзаменационных бланков\n"
              << "  works [смещение] [размер страницы]\n  work <UUID>\n  print-materials <UUID> <ID группы>\n  print-extra <UUID> <число листов>\n"
              << "  equipment | watch\n  scan <каталог> <число сторон> [--dpi=300|--dpi=600]\n  print <PDF>\n  devices\n  diagnostics\n  resources\n  options <сканер>\n  profiles\n"
              << "  scan <сканер> <каталог> <число сторон> [настройки.json]\n"
              << "  login <auth.json>\n  refresh\n  logout\n  state <UUID> <state.json>\n"
              << "  process <файл или каталог> <сеанс> [UUID] [state.json]\n"
              << "  identify <сеанс> <страница> <тип> <номер>\n  correct <сеанс> <страница> <поле> <индекс с нуля> <символ>\n  pending\n  resume <сеанс или каталог сканов>\n  prepare <сеанс> [offline]\n  submit <сеанс>\n  printers\n  print-options <принтер>\n  print <принтер> <PDF> [настройки.json]\n  print-jobs <принтер>\n  cancel-print <принтер> <номер>\n"
              << "DE_DATA — каталог данных; DE_AUTH — файл входа; DE_TOKEN — готовый токен.\n"
              << "Для login нужны DE_LOGIN и DE_PASSWORD. DE_BACKEND задаёт HTTPS API.\n";
}
}

int main(int argc, char** argv) {
    using namespace de;
    try {
        cv::setNumThreads(static_cast<int>(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 4u)));
        if (argc < 2 || std::string(argv[1]) == "help" || std::string(argv[1]) == "--help") { help(); return 0; }
        const std::string command = argv[1];
        recover_sessions();
        const auto data = data_directory(argv[0]);
        Json result;
        if ((command == "equipment" || command == "watch") && argc == 2) {
            Json previous;
            do {
                for (const std::string kind : {"scanner","printer"}) {
                    try { result[kind] = equipment(kind); }
                    catch (const std::exception& error) { result[kind] = {{"status","error"},{"message",error.what()}}; }
                }
                if (command != "watch") break;
                if (previous != result) std::cout << result.dump() << std::endl;
                previous = result;
                std::this_thread::sleep_for(std::chrono::seconds(4));
            } while (true);
        } else if (command == "profiles" && argc == 2) {
            result = Scanner().devices();
        } else if (command == "trial" && argc == 4) result = trial_scan(argv[2],argv[3],data);
        else if (command == "identify" && argc == 6) result = identify_page(argv[2],data,argv[3],argv[4],argv[5]);
        else if (command == "correct" && argc == 7) result = correct_symbol(argv[2],data,argv[3],argv[4],static_cast<size_t>(std::stoul(argv[5])),argv[6]);
        else if (command == "correct-field" && argc == 6) result = correct_field(argv[2],data,argv[3],argv[4],argv[5]);
        else if (command == "pending" && argc == 2) result = pending_sessions();
        else if (command == "resume" && argc == 3) {
            std::unique_ptr<Backend> connection;
            if (!token().empty()) { refresh_auth(); connection = std::make_unique<Backend>(backend()); }
            result = resume_session(argv[2],data,connection.get());
        }
        else if (command == "resources" && argc == 2) result = resources().json();
        else if (command == "diagnostics" && argc == 2) result = Scanner().devices(true);
        else if (command == "printers" && argc == 2) result = printers();
        else if (command == "print-options" && argc == 3) result = print_options(argv[2]);
        else if (command == "print" && argc == 3) result = print_document(selected_device("printer"),argv[2],Json::object());
        else if (command == "print" && argc >= 4 && argc <= 5) result = print_document(argv[2],argv[3],argc == 5 ? read_json(argv[4]) : Json::object());
        else if (command == "print-jobs" && argc == 3) result = print_jobs(argv[2]);
        else if (command == "cancel-print" && argc == 4) { cancel_print(argv[2],std::stoi(argv[3])); result = {{"cancelled",true}}; }
        else if (command == "devices" && argc == 2) result = Scanner().devices();
        else if (command == "options" && argc == 3) result = Scanner().options(argv[2]);
        else if (command == "scan" && (argc == 4 || (argc == 5 && (std::string(argv[4]) == "--dpi=300" || std::string(argv[4]) == "--dpi=600")))) {
            const auto name = selected_device("scanner");
            Scanner scanner;
            auto options = automatic_scanner_options(scanner,name,data);
            options["resolution"] = argc == 5 ? std::stoi(argv[4]+6) : 300;
            result = scanner.scan(name,options,argv[2],std::stoi(argv[3]));
        }
        else if (command == "scan" && argc >= 5 && argc <= 6) {
            Scanner scanner;
            Json options = argc == 6 ? read_json(argv[5]) : automatic_scanner_options(scanner,argv[2],data);
            result = scanner.scan(argv[2], options, argv[3], std::stoi(argv[4]));
        } else if (command == "login" && argc == 3) {
            const auto login = environment("DE_LOGIN"), password = environment("DE_PASSWORD");
            if (login.empty() || password.empty()) throw std::runtime_error("Для входа задайте DE_LOGIN и DE_PASSWORD");
            std::random_device random;
            std::ostringstream fingerprint;
            for (int i = 0; i < 8; ++i) fingerprint << std::hex << random();
            const auto device = fingerprint.str();
            Backend connection(backend_url(), "");
            std::array<char, 256> host{};
            gethostname(host.data(), host.size() - 1);
            auto auth = connection.request("POST", "/auth/login", {{"login", login}, {"password", password},
                {"client_type", "station"}, {"device_fingerprint", device}, {"device_name", std::string(host.data())}});
            auth["device_fingerprint"] = device;
            write_json(argv[2], auth);
            result = {{"authenticated", true}, {"file", std::filesystem::absolute(argv[2]).string()}};
        } else if (command == "refresh" && argc == 2) { refresh_auth(); result = {{"refreshed", true}}; }
        else if (command == "logout" && argc == 2) {
            const auto path = environment("DE_AUTH");
            if (path.empty()) throw std::runtime_error("Задайте DE_AUTH");
            auto auth = read_auth(path);
            backend().request("POST", "/auth/logout", {{"refresh_token", auth.at("refresh_token")}});
            std::filesystem::remove(path); result = {{"logged_out", true}};
        } else if (command == "works" && argc >= 2 && argc <= 4) {
            const int offset = argc >= 3 ? parameter(argv[2],0,2147483647) : 0;
            const int limit = argc >= 4 ? parameter(argv[3],1,200) : 100;
            refresh_auth();
            result = backend().request("GET","/works/station/catalog?offset="+std::to_string(offset)+"&limit="+std::to_string(limit));
        } else if (command == "work" && argc == 3) {
            const auto id = work_id(argv[2]);
            refresh_auth();
            result = backend().request("GET","/works/"+id+"/station/print");
        } else if ((command == "print-materials" || command == "print-extra") && argc == 4) {
            const auto id = work_id(argv[2]);
            const bool extra = command == "print-extra";
            const int value = parameter(argv[3],1,extra ? 200 : 2147483647);
            const auto printer = selected_device("printer");
            refresh_auth();
            result = backend().print_pdf(printer,"/works/"+id+"/station/"+
                (extra ? "extra-blanks" : "materials/"+std::to_string(value)),extra ? value : 0);
        } else if (command == "state" && argc == 4) {
            refresh_auth(); result = backend().request("GET", "/works/" + work_id(argv[2]) + "/scan-state");
            write_json(argv[3], result); result = {{"saved", std::filesystem::absolute(argv[3]).string()}};
        } else if ((command == "process" || command == "process-live") && argc >= 4 && argc <= 6) {
            const auto work = argc >= 5 ? work_id(argv[4]) : "";
            const auto state = argc == 6 ? read_json(argv[5]) : Json::object();
            std::unique_ptr<Backend> connection;
            if (argc < 6 && !token().empty()) {
                try { refresh_auth(); } catch (const std::exception&) { std::cerr << "Сессия входа не обновилась; обработка сканов продолжается\n"; }
                connection = std::make_unique<Backend>(backend());
            }
            result = process_session(argv[2], argv[3], data, state, work, connection.get(), command == "process-live");
        } else if (command == "prepare" && (argc == 3 || (argc == 4 && std::string(argv[3]) == "offline"))) {
            if (argc == 3) refresh_auth();
            result = prepare(argv[2], data, argc == 4);
        } else if (command == "submit" && argc == 3) { refresh_auth(); result = submit(argv[2], data); }
        else { help(); return 2; }
        std::cout << result.dump(2) << '\n';
        return !result.is_object() || result.value("ready", true) ? 0 : 3;
    } catch (const std::exception& error) {
        std::cerr << Json{{"error", error.what()}}.dump() << '\n'; return 1;
    }
}
