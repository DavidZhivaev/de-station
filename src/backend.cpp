#include "station.hpp"

#include <array>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <curl/curl.h>
#include <cstdio>
#include <fstream>
#include <fpdfview.h>

namespace de {
struct Backend::Transport {
    CURL* handle = curl_easy_init();
    std::mutex mutex;
    Transport() { if (!handle) throw std::runtime_error("Не удалось создать HTTPS-запрос"); }
    ~Transport() { curl_easy_cleanup(handle); }
};
static size_t receive(char* bytes, size_t size, size_t count, void* context) {
    const size_t length = size * count;
    auto& result = *static_cast<std::string*>(context);
    if (length > 16000000 || result.size() > 16000000 - length) return 0;
    try { result.append(bytes, length); } catch (...) { return 0; }
    return length;
}

Backend::Backend(std::string base, std::string token) : base_(std::move(base)), token_(std::move(token)) {
    if (!base_.starts_with("https://")) throw std::runtime_error("Бэкенд должен использовать HTTPS");
    while (base_.ends_with('/')) base_.pop_back();
    if (base_.find_first_of("\r\n?#") != std::string::npos || token_.find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("Неверный адрес или токен");
    static const auto initialized = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (initialized != CURLE_OK) throw std::runtime_error("Не удалось запустить HTTPS");
    transport_ = std::make_shared<Transport>();
}

static size_t receive_pdf(char* bytes, size_t size, size_t count, void* context) {
    auto* file = static_cast<std::FILE*>(context);
    const auto offset = std::ftell(file);
    constexpr size_t limit = 512ULL*1024*1024;
    if (offset < 0 || size == 0 || count > limit/size || static_cast<size_t>(offset) > limit-size*count) return 0;
    return std::fwrite(bytes,1,size*count,file);
}

static std::string perform(CURL* handle, const std::string& base, const std::string& token, const std::string& method, const std::string& path, const Json& body, std::FILE* pdf = nullptr) {
    if (!path.starts_with('/') || path.find_first_of("\r\n") != std::string::npos)
        throw std::runtime_error("Неверный путь API");
    if (method != "GET" && method != "POST") throw std::runtime_error("Неподдерживаемый метод API");
    curl_easy_reset(handle);
    const auto request = std::unique_ptr<CURL, void(*)(CURL*)>(handle, [](CURL*) {});
    const auto url = base + path;
    const auto encoded = body.is_null() ? std::string{} : body.dump();
    if (encoded.size() > 250000000) throw std::runtime_error("Пакет превышает допустимый размер");
    std::string response;
    curl_slist* raw_headers = nullptr;
    raw_headers = curl_slist_append(raw_headers, pdf ? "Accept: application/pdf" : "Accept: application/json");
    raw_headers = curl_slist_append(raw_headers, "Content-Type: application/json");
    if (!token.empty()) raw_headers = curl_slist_append(raw_headers, ("Authorization: Bearer " + token).c_str());
    std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)> headers(raw_headers, curl_slist_free_all);
    curl_easy_setopt(request.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(request.get(), CURLOPT_HTTPHEADER, headers.get());
    curl_easy_setopt(request.get(), CURLOPT_WRITEFUNCTION, pdf ? receive_pdf : receive);
    curl_easy_setopt(request.get(), CURLOPT_WRITEDATA, pdf ? static_cast<void*>(pdf) : static_cast<void*>(&response));
    curl_easy_setopt(request.get(), CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(request.get(), CURLOPT_SSL_VERIFYHOST, 2L);
    const auto* custom_ca = std::getenv("DE_CA_FILE");
    if (custom_ca && *custom_ca) curl_easy_setopt(request.get(),CURLOPT_CAINFO,custom_ca);
    else for (const auto* certificate : {"/etc/ssl/certs/ca-certificates.crt","/etc/pki/tls/certs/ca-bundle.crt","/etc/ssl/ca-bundle.pem"})
        if (std::filesystem::exists(certificate)) { curl_easy_setopt(request.get(),CURLOPT_CAINFO,certificate); break; }
    curl_easy_setopt(request.get(), CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(request.get(), CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(request.get(), CURLOPT_TIMEOUT, pdf ? 600L : method == "GET" ? 45L : 300L);
    if (pdf) {
        curl_easy_setopt(request.get(), CURLOPT_BUFFERSIZE, 256L*1024);
        curl_easy_setopt(request.get(), CURLOPT_MAXFILESIZE_LARGE, static_cast<curl_off_t>(512ULL*1024*1024));
    }
    curl_easy_setopt(request.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(request.get(), CURLOPT_USERAGENT, "de-station/0.2");
    if (method == "POST") {
        curl_easy_setopt(request.get(), CURLOPT_POST, 1L);
        curl_easy_setopt(request.get(), CURLOPT_POSTFIELDS, encoded.c_str());
        curl_easy_setopt(request.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(encoded.size()));
    }
    auto result = curl_easy_perform(request.get());
    if (result != CURLE_OK) throw std::runtime_error(std::string("Ошибка HTTPS: ") + curl_easy_strerror(result) +
        (method == "POST" ? ". Результат отправки неизвестен; перед повтором проверьте scan-state" : ""));
    long status = 0;
    curl_easy_getinfo(request.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) throw ApiError(status,Json::parse(response,nullptr,false));
    if (pdf) {
        char* type = nullptr;
        curl_easy_getinfo(handle,CURLINFO_CONTENT_TYPE,&type);
        if (status != 200 || !type || std::string_view(type).substr(0,std::string_view(type).find(';')) != "application/pdf")
            throw std::runtime_error("Сервер не вернул полный PDF");
    }
    return response;
}

Json Backend::request(const std::string& method, const std::string& path, const Json& body) const {
    const std::lock_guard lock(transport_->mutex);
    const auto response = perform(transport_->handle, base_, token_, method, path, body);
    return response.empty() ? Json::object() : Json::parse(response);
}

Json Backend::print_pdf(const std::string& printer, const std::string& path, int extra_count) const {
    if (extra_count < 0 || extra_count > 200) throw std::runtime_error("Неверное количество бланков");
    check_printer(printer);
    std::unique_ptr<std::FILE,decltype(&std::fclose)> file(std::tmpfile(),std::fclose);
    if (!file) throw std::runtime_error("Не удалось открыть временный файл печати");
    {
        const std::lock_guard lock(transport_->mutex);
        perform(transport_->handle,base_,token_,extra_count ? "POST" : "GET",path,
                extra_count ? Json{{"count",extra_count}} : Json(nullptr),file.get());
    }
    if (std::fflush(file.get()) || std::ferror(file.get())) throw std::runtime_error("Сбой записи PDF");
    const auto bytes = std::ftell(file.get());
    const auto name = "/proc/self/fd/"+std::to_string(fileno(file.get()));
    std::ifstream stream(name,std::ios::binary);
    if (bytes < 10 || !stream.seekg(std::max(0L,bytes-1024))) throw std::runtime_error("Пустой PDF");
    const std::string tail((std::istreambuf_iterator<char>(stream)),std::istreambuf_iterator<char>());
    if (tail.find("%%EOF") == std::string::npos) throw std::runtime_error("Получен неполный PDF");
    static const bool initialized = [] { FPDF_InitLibrary(); return true; }();
    static_cast<void>(initialized);
    std::unique_ptr<std::remove_pointer_t<FPDF_DOCUMENT>,decltype(&FPDF_CloseDocument)> doc(
        FPDF_LoadDocument(name.c_str(),nullptr),FPDF_CloseDocument);
    const int pages = doc ? FPDF_GetPageCount(doc.get()) : 0;
    if (pages <= 0 || pages > 10000 || (extra_count && pages != 2*extra_count))
        throw std::runtime_error("Некорректный PDF или число сторон");
    auto result = print_document(printer,name,Json::object());
    result["bytes"] = bytes;
    result["pages"] = pages;
    return result;
}

std::string Backend::download(const std::string& path) const {
    const std::lock_guard lock(transport_->mutex);
    return perform(transport_->handle, base_, token_, "GET", path, nullptr);
}
}
