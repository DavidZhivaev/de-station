#include "station.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <fcntl.h>
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace de {
Json read_json(const Path& path) {
    std::ifstream stream(path);
    if (!stream) throw std::runtime_error("Не удалось открыть " + path.string());
    return Json::parse(stream);
}

void ensure_directory(const Path& path) {
    if (path.empty()) return;
    if (std::filesystem::exists(path)) {
        if (!std::filesystem::is_directory(path)) throw std::runtime_error("Вместо каталога найден файл: " + path.string());
        return;
    }
    ensure_directory(path.parent_path());
    if (::mkdir(path.c_str(),0700) != 0 && errno != EEXIST) throw std::runtime_error("Не удалось создать каталог " + path.string());
    for (const auto& directory : {path,path.parent_path().empty() ? Path(".") : path.parent_path()}) {
        const int fd = ::open(directory.c_str(),O_RDONLY|O_DIRECTORY);
        if (fd < 0) throw std::runtime_error("Не удалось проверить каталог " + directory.string());
        const int saved = ::fsync(fd); ::close(fd);
        if (saved != 0) throw std::runtime_error("Не удалось сохранить каталог " + directory.string());
    }
}

void write_bytes(const Path& path, const std::string& value) {
    ensure_directory(path.parent_path());
    auto temporary = path;
    temporary += ".part";
    const int file = ::open(temporary.c_str(),O_CREAT|O_TRUNC|O_WRONLY|O_NOFOLLOW,0600);
    if (file < 0) throw std::runtime_error("Не удалось записать " + path.string());
    if (fchmod(file,0600) != 0) { ::close(file); throw std::runtime_error("Не удалось установить права файла"); }
    size_t offset = 0;
    while (offset < value.size()) {
        const auto written = ::write(file,value.data()+offset,value.size()-offset);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { ::close(file); throw std::runtime_error("Не удалось сохранить " + path.string()); }
        offset += static_cast<size_t>(written);
    }
    const auto saved = ::fsync(file);
    ::close(file);
    if (saved != 0) throw std::runtime_error("Не удалось сбросить файл на диск " + path.string());
    std::filesystem::rename(temporary, path);
    const auto directory = path.parent_path().empty() ? Path(".") : path.parent_path();
    const int parent = ::open(directory.c_str(),O_RDONLY | O_DIRECTORY);
    if (parent < 0) throw std::runtime_error("Не удалось сохранить каталог " + directory.string());
    const auto renamed = ::fsync(parent);
    ::close(parent);
    if (renamed != 0) throw std::runtime_error("Не удалось сбросить каталог на диск " + directory.string());
}

void write_json(const Path& path, const Json& value) {
    write_bytes(path, value.dump(2) + "\n");
}

std::string base64(const std::vector<unsigned char>& bytes) {
    const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        unsigned value = static_cast<unsigned>(bytes[i]) << 16;
        if (i + 1 < bytes.size()) value |= static_cast<unsigned>(bytes[i + 1]) << 8;
        if (i + 2 < bytes.size()) value |= bytes[i + 2];
        out += alphabet[(value >> 18) & 63];
        out += alphabet[(value >> 12) & 63];
        out += i + 1 < bytes.size() ? alphabet[(value >> 6) & 63] : '=';
        out += i + 2 < bytes.size() ? alphabet[value & 63] : '=';
    }
    return out;
}

std::string image_pdf(const std::vector<cv::Mat>& pages, const std::string& title) {
    if (pages.empty()) throw std::runtime_error("PDF без страниц");
    if (title.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789") != std::string::npos)
        throw std::runtime_error("Неверный тип PDF");
    std::vector<std::string> objects(3 + pages.size() * 3);
    objects[0] = "<< /Type /Catalog /Pages 2 0 R >>";
    objects[1] = "<< /Type /Pages /Count " + std::to_string(pages.size()) + " /Kids [";
    const auto pdf_title = title == "trial" ? std::string("<FEFF0410043F0440043E0431043004460438044F00200441043A0430043D04380440043E04320430043D0438044F>") : "(" + title + ")";
    objects[2] = "<< /Title " + pdf_title + " >>";
    for (size_t i = 0; i < pages.size(); ++i) {
        auto image = gray_image(pages[i]);
        if (image.empty()) throw std::runtime_error("Пустая страница PDF");
        const auto id = 4 + i * 3;
        objects[1] += std::to_string(id) + " 0 R ";
        const double width = image.cols * 72.0 / 300;
        const double height = image.rows * 72.0 / 300;
        const auto w = std::to_string(width), h = std::to_string(height);
        objects[id - 1] = "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 " + w + " " + h +
            "] /Resources << /XObject << /Im " + std::to_string(id + 1) + " 0 R >> >> /Contents " +
            std::to_string(id + 2) + " 0 R >>";
        std::vector<unsigned char> png;
        if (!cv::imencode(".png",image,png,{cv::IMWRITE_PNG_COMPRESSION,3}))
            throw std::runtime_error("Не удалось упаковать страницу");
        std::string packed;
        size_t offset = 8;
        while (offset+12 <= png.size()) {
            const size_t length = (static_cast<size_t>(png[offset])<<24) | (static_cast<size_t>(png[offset+1])<<16) |
                                  (static_cast<size_t>(png[offset+2])<<8) | png[offset+3];
            if (length > png.size()-offset-12) throw std::runtime_error("Неверный поток PNG");
            const std::string chunk(reinterpret_cast<const char*>(png.data()+offset+4),4);
            if (chunk == "IHDR" && (length != 13 || png[offset+16] != 8 || png[offset+17] != 0 || png[offset+20] != 0))
                throw std::runtime_error("Неподдерживаемый чёрно-белый поток PNG");
            if (chunk == "IDAT") packed.append(reinterpret_cast<const char*>(png.data()+offset+8),length);
            offset += length+12;
        }
        if (packed.empty()) throw std::runtime_error("Пустой поток PNG");
        objects[id] = "<< /Type /XObject /Subtype /Image /Width " + std::to_string(image.cols) +
            " /Height " + std::to_string(image.rows) + " /ColorSpace /DeviceGray /BitsPerComponent 8 /Filter /FlateDecode" +
            " /DecodeParms << /Predictor 15 /Colors 1 /BitsPerComponent 8 /Columns " + std::to_string(image.cols) + " >> /Length " +
            std::to_string(packed.size()) + " >>\nstream\n" + packed + "\nendstream";
        const std::string content = "q " + w + " 0 0 " + h + " 0 0 cm /Im Do Q\n";
        objects[id + 1] = "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" + content + "endstream";
    }
    objects[1] += "] >>";
    std::ostringstream out;
    out << "%PDF-1.4\n";
    std::vector<std::streamoff> offsets;
    for (size_t i = 0; i < objects.size(); ++i) {
        offsets.push_back(out.tellp());
        out << i + 1 << " 0 obj\n" << objects[i] << "\nendobj\n";
    }
    const auto xref = out.tellp();
    out << "xref\n0 " << objects.size() + 1 << "\n0000000000 65535 f \n";
    for (auto offset : offsets) out << std::setw(10) << std::setfill('0') << offset << " 00000 n \n";
    out << "trailer\n<< /Size " << objects.size() + 1 << " /Root 1 0 R /Info 3 0 R >>\nstartxref\n" << xref << "\n%%EOF\n";
    return out.str();
}

std::vector<std::string> letters(const std::string& text) {
    std::vector<std::string> result;
    for (size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        const size_t length = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
        if (i + length > text.size() || (length > 1 && c < 0xc2)) throw std::runtime_error("Неверная строка UTF-8");
        for (size_t j = 1; j < length; ++j)
            if ((static_cast<unsigned char>(text[i + j]) & 0xc0) != 0x80) throw std::runtime_error("Неверная строка UTF-8");
        result.push_back(text.substr(i, length));
        i += length;
    }
    return result;
}

bool decimal(const std::string& text, size_t length) {
    return text.size() == length && text.find_first_not_of("0123456789") == std::string::npos;
}

cv::Mat gray_image(const cv::Mat& image) {
    if (image.empty() || image.depth() != CV_8U) throw std::runtime_error("Нужен непустой 8-битный скан");
    if (image.channels() == 1) return image;
    cv::Mat gray;
    cv::cvtColor(image, gray, image.channels() == 4 ? cv::COLOR_BGRA2GRAY : cv::COLOR_BGR2GRAY);
    return gray;
}

std::string Cell::value() const {
    if (empty || filled || probs.empty()) return "";
    return std::max_element(probs.begin(), probs.end(), [](const auto& a, const auto& b) { return a.second < b.second; })->first;
}

double Cell::probability(const std::string& symbol) const {
    const auto it = probs.find(symbol);
    return it == probs.end() ? 0 : it->second;
}

Json Cell::json() const {
    return {{"probs", probs}, {"empty", empty}, {"filled", filled}, {"disagreement", disagreement}, {"ink", ink}};
}

Cell Cell::from_json(const Json& data) {
    Cell cell;
    cell.empty = data.value("empty", false);
    cell.filled = data.value("filled", false);
    cell.disagreement = data.value("disagreement", false);
    cell.ink = data.value("ink", 0.0);
    const auto& probabilities = data.contains("probs") ? data.at("probs") : data;
    double mass = 0;
    for (auto it = probabilities.begin(); it != probabilities.end(); ++it) {
        if (!it.value().is_number()) continue;
        double value = it.value().get<double>();
        if (!std::isfinite(value) || value < 0 || value > 1) throw std::runtime_error("Неверная вероятность символа");
        cell.probs[it.key()] = value;
        mass += value;
    }
    if (mass > 1.0001) throw std::runtime_error("Сумма вероятностей больше единицы");
    return cell;
}

std::string greedy(const Field& cells) {
    std::string text;
    for (const auto& cell : cells) text += cell.value();
    return text;
}

bool blank(const Field& cells) {
    return !cells.empty() && std::all_of(cells.begin(), cells.end(), [](const auto& cell) { return cell.empty && !cell.filled; });
}

Field field_from_json(const Json& data) {
    if (!data.is_array()) throw std::runtime_error("Неверное поле клеток");
    Field cells;
    for (const auto& value : data) cells.push_back(Cell::from_json(value));
    return cells;
}

Json field_json(const Field& cells) {
    auto out = Json::array();
    for (const auto& cell : cells) out.push_back(cell.json());
    return out;
}

double field_score(const Field& cells, const std::string& text, bool allow_gaps) {
    const auto chars = letters(text);
    if (!allow_gaps) {
        if (cells.size() != chars.size()) return -1000;
        double score = 0;
        for (size_t i = 0; i < cells.size(); ++i) {
            if (cells[i].empty || cells[i].filled || cells[i].probs.empty()) score += std::log(0.1);
            else score += std::log(std::max(1e-6, cells[i].probability(chars[i])));
        }
        return chars.empty() ? -1000 : score / static_cast<double>(chars.size());
    }
    std::vector<double> previous(chars.size() + 1), current(chars.size() + 1);
    for (size_t j = 0; j <= chars.size(); ++j) previous[j] = static_cast<double>(j) * std::log(0.03);
    for (const auto& cell : cells) {
        const double skip = cell.empty ? 0 : std::log(cell.filled ? 0.9 : 0.12);
        current[0] = previous[0] + skip;
        for (size_t j = 1; j <= chars.size(); ++j) {
            const double emission = std::log(std::max(1e-6, cell.probability(chars[j - 1])));
            current[j] = std::max({previous[j] + skip, current[j - 1] + std::log(0.03), previous[j - 1] + emission});
        }
        previous.swap(current);
    }
    return chars.empty() ? -1000 : previous.back() / static_cast<double>(chars.size());
}

Json Page::json() const {
    Json fields_json = Json::object();
    for (const auto& [name, cells] : fields) fields_json[name] = field_json(cells);
    return {{"identity", identity.json()}, {"fields", fields_json}, {"image", image.string()}};
}

Page Page::from_json(const Json& value) {
    Page page;
    const auto& identity = value.at("identity");
    page.identity.type = identity.value("type", "");
    page.identity.code = identity.value("code", "");
    page.identity.work = identity.value("work", "");
    page.identity.source = identity.value("source", "");
    page.identity.conflict = identity.value("conflict", false);
    page.identity.barcodes = identity.value("barcodes", std::vector<std::string>{});
    page.image = value.value("image", "");
    for (auto it = value.at("fields").begin(); it != value.at("fields").end(); ++it)
        page.fields[it.key()] = field_from_json(it.value());
    return page;
}

const Field& Page::field(const std::string& name) const {
    static const Field empty;
    auto it = fields.find(name);
    return it == fields.end() ? empty : it->second;
}
}
