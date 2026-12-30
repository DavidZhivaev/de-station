#include "station.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <fstream>
#include <memory>
#include <sstream>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <sane/sane.h>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace de {
static void sane_check(SANE_Status status, const std::string& action) {
    if (status != SANE_STATUS_GOOD) throw std::runtime_error(action + ": " + sane_strstatus(status));
}

struct Device {
    SANE_Handle handle = nullptr;
    explicit Device(const std::string& name) { sane_check(sane_open(name.c_str(), &handle), "Открытие сканера"); }
    ~Device() { if (handle) { sane_cancel(handle); sane_close(handle); } }
};

Scanner::Scanner() { sane_check(sane_init(nullptr, nullptr), "Запуск SANE"); }
Scanner::~Scanner() { sane_exit(); }

Json device_selection(const Json& devices, const std::string& preferred) {
    Json result{{"available",devices},{"status",devices.empty() ? "unavailable" : devices.size() > 1 ? "multiple" : "available"}};
    size_t matches = 0;
    for (const auto& entry : devices) {
        if (devices.size() == 1 || entry.at("id") == preferred) {
            result["selected"] = entry.at("name");
            result["id"] = entry.at("id");
            ++matches;
        }
    }
    if (matches > 1) { result.erase("selected"); result.erase("id"); }
    return result;
}

Json Scanner::devices(bool include_incompatible) const {
    const SANE_Device** devices = nullptr;
    sane_check(sane_get_devices(&devices, SANE_FALSE), "Поиск сканеров");
    Json result = Json::array();
    std::vector<Json> found;
    for (size_t i = 0; devices && devices[i]; ++i)
        found.push_back({{"name", devices[i]->name}, {"vendor", devices[i]->vendor}, {"model", devices[i]->model}, {"type", devices[i]->type}});
    for (auto& entry : found) {
        auto description = entry.value("name","")+" "+entry.value("type","")+" "+entry.value("model","");
        std::transform(description.begin(),description.end(),description.begin(),[](unsigned char c){return static_cast<char>(std::tolower(c));});
        const bool camera = description.starts_with("v4l") || description.find("camera") != std::string::npos ||
            description.find("webcam") != std::string::npos || description.find("/dev/video") != std::string::npos;
        auto capability = camera ? Json{{"compatible",false},{"reason","Видеокамера"}} : probe(entry.at("name"));
        entry["capability"] = capability;
        if (capability.at("compatible").get<bool>() || include_incompatible) result.push_back(std::move(entry));
    }
    return result;
}

static Json describe(SANE_Handle handle, int index) {
    if (index < 0) return nullptr;
    const auto* descriptor = sane_get_option_descriptor(handle, index);
    if (!descriptor || descriptor->type == SANE_TYPE_GROUP) return nullptr;
    Json result{{"name", descriptor->name ? descriptor->name : ""}, {"active", SANE_OPTION_IS_ACTIVE(descriptor->cap)},
                {"settable", SANE_OPTION_IS_SETTABLE(descriptor->cap)}, {"type", descriptor->type}, {"unit", descriptor->unit}};
    if (descriptor->constraint_type == SANE_CONSTRAINT_STRING_LIST) {
        result["values"] = Json::array();
        for (auto value = descriptor->constraint.string_list; *value; ++value) result["values"].push_back(*value);
    }
    if (descriptor->constraint_type == SANE_CONSTRAINT_WORD_LIST) {
        result["values"] = Json::array();
        for (int i = 1; i <= descriptor->constraint.word_list[0]; ++i) {
            auto value = descriptor->constraint.word_list[i];
            result["values"].push_back(descriptor->type == SANE_TYPE_FIXED ? SANE_UNFIX(value) : static_cast<double>(value));
        }
    }
    if (descriptor->constraint_type == SANE_CONSTRAINT_RANGE) {
        const auto* range = descriptor->constraint.range;
        const double scale = descriptor->type == SANE_TYPE_FIXED ? 1.0 / 65536 : 1;
        result["range"] = {range->min * scale, range->max * scale, range->quant * scale};
    }
    if (SANE_OPTION_IS_ACTIVE(descriptor->cap) && descriptor->type != SANE_TYPE_BUTTON) {
        std::vector<unsigned char> bytes(static_cast<size_t>(descriptor->size) + 1);
        if (sane_control_option(handle, index, SANE_ACTION_GET_VALUE, bytes.data(), nullptr) == SANE_STATUS_GOOD) {
            if (descriptor->type == SANE_TYPE_STRING) result["current"] = reinterpret_cast<const char*>(bytes.data());
            else if (descriptor->size == sizeof(SANE_Word)) {
                SANE_Word value;
                std::memcpy(&value, bytes.data(), sizeof(value));
                result["current"] = descriptor->type == SANE_TYPE_FIXED ? SANE_UNFIX(value) : static_cast<double>(value);
            }
        }
    }
    return result;
}

Json Scanner::options(const std::string& name) const {
    Device device(name);
    Json result = Json::array();
    SANE_Int count = 0;
    sane_check(sane_control_option(device.handle, 0, SANE_ACTION_GET_VALUE, &count, nullptr), "Чтение настроек");
    for (int i = 1; i < count; ++i) {
        auto option = describe(device.handle, i);
        if (!option.is_null()) result.push_back(std::move(option));
    }
    return result;
}

static std::string normalize(std::string text) {
    std::string result;
    for (unsigned char c : text) if (std::isalnum(c)) result += static_cast<char>(std::tolower(c));
    return result;
}

Json scanner_profile(const Json& catalog, const std::string& os, const std::string& name) {
    for (const auto& system : catalog) if (system.at("os") == os)
        for (const auto& scanner : system.at("options"))
            if (normalize(scanner.at("name")) == normalize(name)) return scanner.at("options");
    return Json::object();
}

static int find_option(SANE_Handle handle, std::string name) {
    static const std::map<std::string, std::string> aliases{{"x", "br-x"}, {"y", "br-y"}, {"l", "tl-x"}, {"t", "tl-y"}};
    name = normalize(name);
    if (aliases.contains(name)) name = normalize(aliases.at(name));
    SANE_Int count = 0;
    sane_check(sane_control_option(handle, 0, SANE_ACTION_GET_VALUE, &count, nullptr), "Чтение настроек");
    for (int i = 1; i < count; ++i) {
        const auto* descriptor = sane_get_option_descriptor(handle, i);
        if (descriptor && descriptor->name && normalize(descriptor->name) == name) return i;
    }
    return -1;
}

static std::string string_value(const SANE_Option_Descriptor& descriptor, const std::string& requested) {
    if (descriptor.constraint_type != SANE_CONSTRAINT_STRING_LIST) return requested;
    auto wanted = normalize(requested);
    for (auto p = descriptor.constraint.string_list; *p; ++p) if (normalize(*p) == wanted) return *p;
    static const std::set<std::string> gray_modes{"gray", "grey", "grayscale", "truegray", "grayscale256levels"};
    if (gray_modes.contains(wanted)) {
        for (auto p = descriptor.constraint.string_list; *p; ++p) if (gray_modes.contains(normalize(*p))) return *p;
    }
    throw std::runtime_error("Драйвер не поддерживает значение " + requested + " для " + descriptor.name);
}

static Json set_option(SANE_Handle handle, const std::string& name, const Json& requested) {
    const int index = find_option(handle, name);
    if (index < 0) throw std::runtime_error("В драйвере нет настройки " + name);
    const auto* descriptor = sane_get_option_descriptor(handle, index);
    if (!SANE_OPTION_IS_ACTIVE(descriptor->cap) || !SANE_OPTION_IS_SETTABLE(descriptor->cap))
        throw std::runtime_error("Недоступна настройка сканера " + name);
    std::vector<unsigned char> bytes(static_cast<size_t>(descriptor->size) + 1);
    if (descriptor->type == SANE_TYPE_STRING) {
        const auto value = string_value(*descriptor, requested.get<std::string>());
        if (value.size() + 1 > static_cast<size_t>(descriptor->size)) throw std::runtime_error("Слишком длинное значение настройки");
        std::memcpy(bytes.data(), value.c_str(), value.size() + 1);
    } else if (descriptor->type == SANE_TYPE_INT || descriptor->type == SANE_TYPE_FIXED || descriptor->type == SANE_TYPE_BOOL) {
        if (descriptor->size != sizeof(SANE_Word)) throw std::runtime_error("Массив настройки не поддерживается: " + name);
        double number = 0;
        if (requested.is_boolean()) number = requested.get<bool>() ? 1 : 0;
        else if (requested.is_number()) number = requested.get<double>();
        else {
            const auto text = requested.get<std::string>();
            const auto normalized = normalize(text);
            if (normalized == "yes" || normalized == "true") number = 1;
            else if (normalized == "no" || normalized == "false") number = 0;
            else {
                size_t end = 0;
                number = std::stod(text, &end);
                const auto suffix = normalize(text.substr(end));
                if (!suffix.empty() && suffix != "mm" && suffix != "dpi") throw std::runtime_error("Неверная единица настройки " + name);
            }
        }
        if (!std::isfinite(number) || std::abs(number) > 32767) throw std::runtime_error("Неверное значение настройки " + name);
        SANE_Word value = descriptor->type == SANE_TYPE_FIXED ? SANE_FIX(number) : static_cast<SANE_Word>(std::round(number));
        std::memcpy(bytes.data(), &value, sizeof(value));
    } else throw std::runtime_error("Неподдерживаемый тип настройки " + name);
    SANE_Int info = 0;
    sane_check(sane_control_option(handle, index, SANE_ACTION_SET_VALUE, bytes.data(), &info), "Настройка " + name);
    auto applied = describe(handle, find_option(handle, name));
    if (applied.is_null()) throw std::runtime_error("Настройка исчезла после применения: " + name);
    applied["inexact"] = (info & SANE_INFO_INEXACT) != 0;
    return applied;
}

static Json current_option(SANE_Handle handle, const std::string& name) {
    const auto option = describe(handle,find_option(handle,name));
    if (option.is_null() || !option.value("active",false) || !option.contains("current"))
        throw std::runtime_error("Не удалось проверить настройку " + name);
    return option.at("current");
}

static double numeric_option(SANE_Handle handle, const std::string& name) {
    const auto value = current_option(handle,name);
    return value.is_number() ? value.get<double>() : std::stod(value.get<std::string>());
}

static void configure_value(SANE_Handle handle, const std::string& name, const Json& value) {
    const auto option = describe(handle,find_option(handle,name));
    if (option.is_null() || !option.value("active",false)) throw std::runtime_error("Нет настройки " + name);
    if (option.value("settable",false)) set_option(handle,name,value);
}

static bool duplex_source(const std::string& value) {
    const auto text = normalize(value);
    return text.find("duplex") != std::string::npos || text.find("both") != std::string::npos || text.find("twosided") != std::string::npos;
}

static Json strict_configuration(SANE_Handle handle, int dpi = 300) {
    Json selected = Json::object();
    std::string source_name;
    for (const auto* name : {"source","scan-source","doc-source"}) if (find_option(handle,name) >= 0) { source_name = name; break; }
    if (!source_name.empty()) {
        auto option = describe(handle,find_option(handle,source_name));
        std::string chosen;
        if (option.contains("values")) for (const auto& value : option.at("values"))
            if (value.is_string() && duplex_source(value.get<std::string>())) { chosen = value; break; }
        if (chosen.empty() && option.contains("values")) for (const auto& value : option.at("values")) {
            if (!value.is_string()) continue;
            const auto text = normalize(value.get<std::string>());
            if (text.find("adf") != std::string::npos || text.find("feeder") != std::string::npos) { chosen = value; break; }
        }
        if (!chosen.empty()) configure_value(handle,source_name,chosen);
        selected[source_name] = current_option(handle,source_name);
    }
    std::string duplex_name;
    for (const auto* name : {"duplex","adf-duplex","scan-duplex","duplex-mode","adf-mode"}) {
        const auto option = describe(handle,find_option(handle,name));
        if (option.is_null() || !option.value("active",false)) continue;
        if (option.at("type") == SANE_TYPE_BOOL || option.at("type") == SANE_TYPE_INT) configure_value(handle,name,true);
        else if (option.contains("values")) for (const auto& value : option.at("values"))
            if (value.is_string() && duplex_source(value.get<std::string>())) { configure_value(handle,name,value); break; }
        duplex_name = name;
        selected[name] = current_option(handle,name);
        break;
    }
    bool duplex = false;
    if (!source_name.empty() && selected.at(source_name).is_string()) duplex = duplex_source(selected.at(source_name));
    if (!duplex_name.empty()) {
        const auto value = current_option(handle,duplex_name);
        duplex |= value.is_number() ? value.get<double>() != 0 : value.is_boolean() ? value.get<bool>() : duplex_source(value.get<std::string>());
    }
    if (!duplex) throw std::runtime_error("Драйвер не подтвердил двусторонний автоподатчик");
    const auto mode = describe(handle,find_option(handle,"mode"));
    if (!mode.is_null() && mode.value("active",false)) {
        std::string gray;
        if (mode.contains("values")) for (const auto& value : mode.at("values")) {
            if (!value.is_string()) continue;
            const auto text = normalize(value.get<std::string>());
            if (text.find("gray") != std::string::npos || text.find("grey") != std::string::npos) { gray = value; break; }
        }
        if (gray.empty() && mode.contains("values")) for (const auto& value : mode.at("values")) {
            const auto text = normalize(value.get<std::string>());
            if (text == "lineart" || text == "blackwhite" || text == "blackandwhite" || text == "binary" || text == "monochrome") { gray = value; break; }
        }
        if (gray.empty() && mode.contains("current") && mode.at("current").is_string()) gray = mode.at("current");
        if (gray.empty()) throw std::runtime_error("Нет чёрно-белого режима");
        const auto text = normalize(gray);
        if (text.find("gray") == std::string::npos && text.find("grey") == std::string::npos && text != "lineart" && text != "blackwhite" && text != "blackandwhite" && text != "binary" && text != "monochrome")
            throw std::runtime_error("Нет чёрно-белого режима");
        configure_value(handle,"mode",gray);
        selected["mode"] = current_option(handle,"mode");
    }
    if (find_option(handle,"preview") >= 0) configure_value(handle,"preview",false);
    std::vector<std::string> resolution;
    if (find_option(handle,"resolution") >= 0) resolution.push_back("resolution");
    for (const auto* name : {"x-resolution","y-resolution"}) if (find_option(handle,name) >= 0) resolution.emplace_back(name);
    if (resolution.empty()) throw std::runtime_error("Драйвер не позволяет проверить 300 DPI");
    for (const auto& name : resolution) {
        configure_value(handle,name,dpi);
        const double actual = numeric_option(handle,name);
        if (!std::isfinite(actual) || std::abs(actual - dpi) > 1e-6) throw std::runtime_error("Драйвер не установил ровно " + std::to_string(dpi) + " DPI");
        selected[name] = actual;
    }
    for (const auto* name : {"tl-x","tl-y","br-x","br-y"}) {
        const auto option = describe(handle,find_option(handle,name));
        if (option.is_null() || !option.value("active",false) || !option.value("settable",false) || !option.contains("range")) continue;
        const bool minimum = std::string(name).starts_with("tl-");
        double value = option.at("range")[minimum ? 0 : 1];
        if (!minimum && option.at("unit") == SANE_UNIT_MM) value = std::min(value,std::string(name) == "br-x" ? 230.0 : 330.0);
        configure_value(handle,name,value); selected[name] = current_option(handle,name);
    }
    for (const auto* name : {"swcrop","swdeskew","autocrop","autocrop-enabled","blank-page-skip"}) {
        const auto option = describe(handle,find_option(handle,name));
        if (!option.is_null() && option.value("active",false) && option.value("settable",false) && option.at("type") == SANE_TYPE_BOOL)
            configure_value(handle,name,false);
    }
    for (const auto* name : {"dfdetect","double-feed-detection","df-detection"}) {
        const auto option = describe(handle,find_option(handle,name));
        if (!option.is_null() && option.value("active",false) && option.at("type") == SANE_TYPE_BOOL) {
            configure_value(handle,name,true); selected[name] = current_option(handle,name);
        }
    }
    if (!source_name.empty()) {
        const auto value = current_option(handle,source_name);
        const auto text = normalize(value.get<std::string>());
        if (text.find("adf") == std::string::npos && text.find("feeder") == std::string::npos && !duplex_source(text))
            throw std::runtime_error("Автоподатчик не остался активным после настройки");
        selected[source_name] = value;
        duplex = duplex_source(value.get<std::string>());
    } else duplex = false;
    if (!duplex_name.empty()) {
        const auto value = current_option(handle,duplex_name);
        duplex |= value.is_number() ? value.get<double>() != 0 : value.is_boolean() ? value.get<bool>() : duplex_source(value.get<std::string>());
        selected[duplex_name] = value;
    }
    if (!duplex) throw std::runtime_error("Duplex сброшен драйвером после настройки");
    for (const auto& name : resolution) if (std::abs(numeric_option(handle,name) - dpi) > 1e-6)
        throw std::runtime_error("Разрешение изменилось после настройки сканера");
    if (!mode.is_null() && mode.value("active",false)) {
        const auto actual_mode = normalize(current_option(handle,"mode").get<std::string>());
        if (actual_mode.find("gray") == std::string::npos && actual_mode.find("grey") == std::string::npos &&
            actual_mode != "lineart" && actual_mode != "blackwhite" && actual_mode != "blackandwhite" && actual_mode != "binary" && actual_mode != "monochrome")
            throw std::runtime_error("Чёрно-белый режим сброшен драйвером");
        selected["mode"] = current_option(handle,"mode");
    } else {
        SANE_Parameters parameters{};
        sane_check(sane_get_parameters(handle,&parameters),"Проверка фиксированного режима сканера");
        if (parameters.format != SANE_FRAME_GRAY) throw std::runtime_error("Драйвер не подтвердил чёрно-белый режим");
    }
    return selected;
}

Json Scanner::probe(const std::string& name) const {
    try {
        Device device(name);
        const auto settings = strict_configuration(device.handle);
        bool supports600 = false;
        try { strict_configuration(device.handle,600); supports600 = true; }
        catch (const std::exception&) {}
        strict_configuration(device.handle);
        return {{"compatible",true},{"duplex",true},{"dpi",300},{"supports600",supports600},{"settings",settings}};
    } catch (const std::exception& error) { return {{"compatible",false},{"reason",error.what()}}; }
}

static cv::Mat read_frame(SANE_Handle handle, const SANE_Parameters& parameters, const Path& cancel) {
    if (parameters.pixels_per_line <= 0 || parameters.pixels_per_line > 40000 || parameters.bytes_per_line <= 0 ||
        parameters.lines > 50000 || (parameters.depth != 1 && parameters.depth != 8 && parameters.depth != 16))
        throw std::runtime_error("Драйвер вернул неподдерживаемый размер кадра");
    std::vector<unsigned char> bytes;
    std::array<unsigned char, 65536> buffer{};
    while (true) {
        if (std::filesystem::exists(cancel)) { sane_cancel(handle); throw std::runtime_error("Сканирование отменено"); }
        SANE_Int length = 0;
        const auto status = sane_read(handle, buffer.data(), static_cast<SANE_Int>(buffer.size()), &length);
        if (length < 0 || length > static_cast<int>(buffer.size())) throw std::runtime_error("Драйвер вернул неверный размер чтения");
        if (bytes.size() + static_cast<size_t>(length) > 512000000) throw std::runtime_error("Кадр превышает ограничение памяти");
        bytes.insert(bytes.end(), buffer.begin(), buffer.begin() + length);
        if (status == SANE_STATUS_EOF) break;
        sane_check(status, "Чтение скана");
        if (length == 0) throw std::runtime_error("Сканер прервал выдачу кадра");
    }
    const auto rows = bytes.size() / static_cast<size_t>(parameters.bytes_per_line);
    if (!rows || rows > 50000 || bytes.size() % static_cast<size_t>(parameters.bytes_per_line) ||
        (parameters.lines >= 0 && rows != static_cast<size_t>(parameters.lines)))
        throw std::runtime_error("Получен неполный кадр сканера");
    const int channels = 1;
    const size_t required = (static_cast<size_t>(parameters.pixels_per_line) * channels * parameters.depth + 7) / 8;
    if (static_cast<size_t>(parameters.bytes_per_line) < required) throw std::runtime_error("Неверная длина строки скана");
    if (parameters.depth == 1) {
        cv::Mat image(static_cast<int>(rows), parameters.pixels_per_line, CV_8U);
        for (int y = 0; y < image.rows; ++y) for (int x = 0; x < image.cols; ++x)
            image.at<unsigned char>(y, x) = (bytes[static_cast<size_t>(y) * parameters.bytes_per_line + static_cast<size_t>(x / 8)] & (0x80 >> (x % 8))) ? 0 : 255;
        return image;
    }
    const int type = CV_MAKETYPE(parameters.depth == 8 ? CV_8U : CV_16U, channels);
    cv::Mat image(static_cast<int>(rows), parameters.pixels_per_line, type, bytes.data(), static_cast<size_t>(parameters.bytes_per_line));
    cv::Mat result;
    if (parameters.depth == 16) image.convertTo(result, CV_MAKETYPE(CV_8U, channels), 1.0 / 257); else result = image.clone();
    return result;
}

Json Scanner::scan(const std::string& name, const Json& requested, const Path& folder, int count) {
    if (count < 2 || count > 10000 || count % 2) throw std::runtime_error("Число сторон должно быть чётным, от 2 до 10000");
    int dpi = 0;
    for (auto it = requested.begin(); it != requested.end(); ++it) if (normalize(it.key()).find("resolution") != std::string::npos) {
        const double value = it.value().is_number() ? it.value().get<double>() : std::stod(it.value().get<std::string>());
        if (value != 300 && value != 600) throw std::runtime_error("Разрешено только ровно 300 или 600 DPI");
        if (dpi && dpi != value) throw std::runtime_error("Разрешение по осям должно совпадать");
        dpi = static_cast<int>(value);
    }
    if (!dpi) dpi = 300;
    if (requested.contains("mode")) {
        const auto mode = normalize(requested.at("mode").get<std::string>());
        if (mode.find("gray") == std::string::npos && mode.find("grey") == std::string::npos &&
            mode != "lineart" && mode != "blackwhite" && mode != "blackandwhite" && mode != "binary" && mode != "monochrome")
            throw std::runtime_error("Нужен чёрно-белый режим сканирования");
    }
    ensure_directory(folder);
    struct AcquisitionLock {
        int fd;
        explicit AcquisitionLock(const Path& path) : fd(::open(path.c_str(),O_CREAT|O_RDWR,0600)) {
            if (fd < 0) throw std::runtime_error("Не удалось открыть журнал сканирования");
            if (flock(fd,LOCK_EX|LOCK_NB) != 0) { ::close(fd); fd = -1; throw std::runtime_error("Сканирование в этот каталог уже идёт"); }
        }
        ~AcquisitionLock() { if (fd >= 0) { flock(fd,LOCK_UN); ::close(fd); } }
    } acquisition_lock(folder / ".lock");
    Device device(name);
    Json applied = Json::array(), paths = Json::array();
    std::set<std::string> done;
    for (const auto& key : {"source", "mode", "resolution"}) if (requested.contains(key)) {
        if (find_option(device.handle,key) >= 0) applied.push_back(set_option(device.handle, key, requested.at(key)));
        done.insert(key);
    }
    for (auto it = requested.begin(); it != requested.end(); ++it)
        if (!done.contains(it.key())) applied.push_back(set_option(device.handle, it.key(), it.value()));
    const auto verified = strict_configuration(device.handle,dpi);
    ensure_directory(folder);
    std::filesystem::permissions(folder, std::filesystem::perms::owner_all);
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        const auto partial_name = entry.path().filename().string();
        if (partial_name.size() != 20 || !partial_name.starts_with("scan-") || !partial_name.ends_with(".png.part") || !decimal(partial_name.substr(5,6),6)) continue;
        const auto target = folder / partial_name.substr(0,15);
        if (!std::filesystem::exists(target) && !cv::imread(entry.path().string(),cv::IMREAD_GRAYSCALE).empty()) {
            std::ifstream stream(entry.path(),std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(stream)),std::istreambuf_iterator<char>());
            const auto rescued = folder / (partial_name + ".recovered");
            write_bytes(rescued,bytes);
            std::filesystem::rename(rescued,target);
            std::filesystem::remove(entry.path());
        }
    }
    int offset = 0;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        const auto filename = entry.path().filename().string();
        if ((filename.size() == 15 || filename.size() == 20) && filename.starts_with("scan-") && (filename.ends_with(".png") || filename.ends_with(".png.part")) && decimal(filename.substr(5,6),6))
            offset = std::max(offset,std::stoi(filename.substr(5,6)));
    }
    Json journal = std::filesystem::exists(folder / "acquisition.json") ? read_json(folder / "acquisition.json") : Json::object();
    offset = std::max(offset,journal.value("last_index",0));
    auto previous = journal.value("files",Json::array());
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        const auto filename = entry.path().filename().string();
        if (filename.size() != 15 || !filename.starts_with("scan-") || !filename.ends_with(".png") || !decimal(filename.substr(5,6),6)) continue;
        const auto absolute = std::filesystem::canonical(entry.path()).string();
        bool listed = false;
        for (const auto& file : previous) listed |= file == absolute;
        if (!listed) previous.push_back(absolute);
    }
    journal["application"] = "de-station";
    journal["device"] = name; journal["settings"] = verified; journal["status"] = "scanning";
    journal["files"] = previous; journal["applied"] = applied; journal["sides_in_attempt"] = 0;
    write_json(folder / "acquisition.json",journal);
    register_session(folder);
    try {
    for (int page = 1; page <= count; ++page) {
        if (std::filesystem::exists(folder / ".cancel")) throw std::runtime_error("Сканирование отменено");
        const auto status = sane_start(device.handle);
        if (status == SANE_STATUS_NO_DOCS) {
            journal["incomplete_pair"] = previous.size() % 2 != 0;
            journal["status"] = previous.size() % 2 ? "incomplete_duplex" : "complete";
            journal["exhausted"] = true;
            write_json(folder / "acquisition.json",journal);
            return {{"files",paths},{"settings",verified},{"exhausted",true},{"status",journal.at("status")}};
        }
        sane_check(status,"Начало сканирования");
        SANE_Parameters parameters{};
        sane_check(sane_get_parameters(device.handle,&parameters),"Параметры кадра");
        if (parameters.format != SANE_FRAME_GRAY || !parameters.last_frame) throw std::runtime_error("Драйвер вернул цветной кадр вместо чёрно-белого");
        auto image = read_frame(device.handle,parameters,folder / ".cancel");
        if (image.empty()) throw std::runtime_error("Сканер не закончил кадр");
        image = gray_image(image);
        std::ostringstream filename;
        filename << "scan-" << std::setw(6) << std::setfill('0') << page + offset << ".png";
        const auto path = folder / filename.str();
        if (std::filesystem::exists(path)) throw std::runtime_error("Файл скана уже существует: " + path.string());
        std::vector<unsigned char> encoded;
        if (!cv::imencode(".png", image, encoded)) throw std::runtime_error("Не удалось сохранить скан");
        write_bytes(path, std::string(encoded.begin(), encoded.end()));
        paths.push_back(path.string());
        previous.push_back(std::filesystem::canonical(path).string());
        journal["last_index"] = page + offset;
        journal["resolutions"][filename.str()] = dpi;
        journal["files"] = previous;
        journal["sides_in_attempt"] = paths.size();
        write_json(folder / "acquisition.json",journal);
    }
    journal["incomplete_pair"] = previous.size() % 2 != 0;
    journal["status"] = previous.size() % 2 ? "incomplete_duplex" : "complete";
    journal.erase("reason");
    journal["exhausted"] = false;
    write_json(folder / "acquisition.json",journal);
    return {{"files", paths}, {"settings",verified}, {"exhausted", false},{"status",journal.at("status")}};
    } catch (const std::exception& error) {
        journal["status"] = std::filesystem::exists(folder / ".cancel") && previous.size() % 2 == 0 ? "complete" : "interrupted";
        journal["cancelled"] = std::filesystem::exists(folder / ".cancel");
        journal["reason"] = error.what();
        journal["incomplete_pair"] = previous.size() % 2 != 0;
        journal["incidents"].push_back({{"reason",error.what()},{"sides",paths.size()}});
        write_json(folder / "acquisition.json",journal);
        throw;
    }
}
}
