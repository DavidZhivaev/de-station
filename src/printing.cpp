#include "station.hpp"

#include <fstream>
#include <array>
#include <cups/cups.h>

namespace de {
struct Destination {
    cups_dest_t* values = nullptr;
    int count = 0;
    cups_dest_t* selected = nullptr;
    cups_dinfo_t* info = nullptr;
    explicit Destination(const std::string& name) {
        count = cupsGetDests2(CUPS_HTTP_DEFAULT,&values);
        for (int i = 0; i < count; ++i) {
            const std::string full = std::string(values[i].name) + (values[i].instance ? "/" + std::string(values[i].instance) : "");
            if (name == full) selected = &values[i];
        }
        if (!selected) { cupsFreeDests(count,values); values = nullptr; throw std::runtime_error("Принтер не найден"); }
        info = cupsCopyDestInfo(CUPS_HTTP_DEFAULT,selected);
        if (!info) { cupsFreeDests(count,values); values = nullptr; throw std::runtime_error("Не получены возможности принтера"); }
    }
    ~Destination() { if (info) cupsFreeDestInfo(info); if (values) cupsFreeDests(count,values); }
};

Json printers() {
    cups_dest_t* destinations = nullptr;
    const int count = cupsGetDests2(CUPS_HTTP_DEFAULT,&destinations);
    Json result = Json::array();
    for (int i = 0; i < count; ++i) {
        const auto& dest = destinations[i];
        Json options = Json::object();
        for (int n = 0; n < dest.num_options; ++n) options[dest.options[n].name] = dest.options[n].value;
        result.push_back({{"name",std::string(dest.name)+(dest.instance ? "/"+std::string(dest.instance) : "")},
                          {"default",dest.is_default != 0},{"options",options}});
    }
    cupsFreeDests(count,destinations);
    return result;
}

Json print_options(const std::string& name) {
    Destination dest(name);
    Json result = Json::object();
    for (const auto* option : {"media","sides","copies","orientation-requested","print-quality","print-color-mode","print-scaling","page-ranges","media-source"}) {
        auto* attribute = cupsFindDestSupported(CUPS_HTTP_DEFAULT,dest.selected,dest.info,option);
        if (!attribute) continue;
        const size_t length = ippAttributeString(attribute,nullptr,0);
        std::vector<char> text(length+1);
        ippAttributeString(attribute,text.data(),text.size());
        result[option] = text.data();
    }
    return result;
}

static Json default_options() {
    return {{"media","iso_a4_210x297mm"},{"copies","1"},{"sides","two-sided-long-edge"},
            {"orientation-requested","3"},{"print-quality","5"},{"print-color-mode","monochrome"},{"print-scaling","none"}};
}

static void check_options(const Destination& dest, const Json& options) {
    for (const auto& [key,setting] : options.items()) {
        const auto& value = setting.get_ref<const std::string&>();
        if (key != "page-ranges" && !cupsCheckDestSupported(CUPS_HTTP_DEFAULT,dest.selected,dest.info,key.c_str(),value.c_str()))
            throw std::runtime_error("Принтер не подтвердил настройку " + key + "=" + value);
    }
}

void check_printer(const std::string& name) {
    check_options(Destination(name),default_options());
}

Json print_document(const std::string& name, const Path& file, const Json& settings) {
    std::ifstream stream(file,std::ios::binary);
    std::array<char,5> header{}; stream.read(header.data(),5);
    if (!stream || std::string(header.data(),5) != "%PDF-") throw std::runtime_error("Для печати нужен PDF");
    stream.clear(); stream.seekg(0);
    Destination dest(name);
    auto options = default_options();
    static const std::set<std::string> allowed{"copies","sides","orientation-requested","print-quality","media-source","page-ranges"};
    for (auto it = settings.begin(); it != settings.end(); ++it) {
        if (!allowed.contains(it.key())) throw std::runtime_error("Неизвестная настройка печати: " + it.key());
        options[it.key()] = it.value().is_string() ? it.value().get<std::string>() : it.value().dump();
    }
    if (!decimal(options.at("copies"),options.at("copies").get<std::string>().size()) || std::stoi(options.at("copies").get<std::string>()) < 1 || std::stoi(options.at("copies").get<std::string>()) > 999)
        throw std::runtime_error("Число копий должно быть от 1 до 999");
    check_options(dest,options);
    cups_option_t* raw = nullptr;
    int count = 0;
    for (auto it = options.begin(); it != options.end(); ++it) {
        const auto value = it.value().get<std::string>();
        count = cupsAddOption(it.key().c_str(),value.c_str(),count,&raw);
    }
    std::unique_ptr<cups_option_t, std::function<void(cups_option_t*)>> guard(raw,[count](auto* value){cupsFreeOptions(count,value);});
    const int job = cupsCreateJob(CUPS_HTTP_DEFAULT,dest.selected->name,"Бланки",count,raw);
    if (job <= 0) throw std::runtime_error("Не удалось создать задание печати");
    try {
        if (cupsStartDocument(CUPS_HTTP_DEFAULT,dest.selected->name,job,"Бланки.pdf",CUPS_FORMAT_PDF,1) != HTTP_STATUS_CONTINUE)
            throw std::runtime_error("Принтер не принял документ");
        std::array<char,65536> buffer{};
        while (stream) {
            stream.read(buffer.data(),static_cast<std::streamsize>(buffer.size()));
            if (stream.gcount() > 0 && cupsWriteRequestData(CUPS_HTTP_DEFAULT,buffer.data(),static_cast<size_t>(stream.gcount())) != HTTP_STATUS_CONTINUE)
                throw std::runtime_error("Оборвалась передача на печать");
        }
        if (!stream.eof() || cupsFinishDocument(CUPS_HTTP_DEFAULT,dest.selected->name) > IPP_STATUS_OK_EVENTS_COMPLETE)
            throw std::runtime_error("Не подтверждена передача на печать");
    } catch (...) { cupsCancelJob2(CUPS_HTTP_DEFAULT,dest.selected->name,job,1); throw; }
    return {{"job",job},{"printer",name},{"settings",options}};
}

Json print_jobs(const std::string& name) {
    cups_job_t* jobs = nullptr;
    const int count = cupsGetJobs2(CUPS_HTTP_DEFAULT,&jobs,name.c_str(),1,CUPS_WHICHJOBS_ALL);
    Json result = Json::array();
    for (int i = 0; i < count; ++i) result.push_back({{"id",jobs[i].id},{"state",jobs[i].state},{"title",jobs[i].title ? jobs[i].title : ""}});
    cupsFreeJobs(count,jobs);
    return result;
}

void cancel_print(const std::string& name, int job) {
    if (job <= 0 || cupsCancelJob2(CUPS_HTTP_DEFAULT,name.c_str(),job,1) > IPP_STATUS_OK_EVENTS_COMPLETE)
        throw std::runtime_error("Не удалось отменить задание печати");
}
}
