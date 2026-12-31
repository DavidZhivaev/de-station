#include "station.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <sys/file.h>
#include <fcntl.h>
#include <unistd.h>
#include <fpdfview.h>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

namespace de {
struct SessionLock {
    int fd = -1;
    explicit SessionLock(const Path& directory) {
        ensure_directory(directory);
        std::filesystem::permissions(directory, std::filesystem::perms::owner_all);
        fd = ::open((directory / ".lock").c_str(), O_CREAT | O_RDWR, 0600);
        if (fd < 0) throw std::runtime_error("Не удалось открыть каталог сеанса");
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) { ::close(fd); fd = -1; throw std::runtime_error("Сеанс уже обрабатывается"); }
    }
    ~SessionLock() { if (fd >= 0) { flock(fd, LOCK_UN); ::close(fd); } }
};

static std::string extension(const Path& path) {
    auto value = path.extension().string();
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return value;
}

static bool supported(const Path& path) {
    static const std::set<std::string> formats{".png", ".jpg", ".jpeg", ".tif", ".tiff", ".bmp", ".pnm", ".pgm", ".ppm", ".pdf"};
    return formats.contains(extension(path));
}

static void input_pages(const Path& path, const std::function<void(const cv::Mat&, int)>& consume, const std::function<bool(int)>& skip = {}) {
    if (extension(path) == ".pdf") {
        static const bool initialized = [] { FPDF_InitLibrary(); return true; }();
        static_cast<void>(initialized);
        std::unique_ptr<std::remove_pointer_t<FPDF_DOCUMENT>,decltype(&FPDF_CloseDocument)> document(FPDF_LoadDocument(path.c_str(),nullptr),FPDF_CloseDocument);
        if (!document || FPDF_GetPageCount(document.get()) > 10000) throw std::runtime_error("Не удалось открыть PDF");
        for (int index = 0; index < FPDF_GetPageCount(document.get()); ++index) {
            if (skip && skip(index)) continue;
            std::unique_ptr<std::remove_pointer_t<FPDF_PAGE>,decltype(&FPDF_ClosePage)> page(FPDF_LoadPage(document.get(),index),FPDF_ClosePage);
            if (!page) throw std::runtime_error("Не удалось открыть страницу PDF");
            const double page_width = FPDF_GetPageWidth(page.get()) * 300 / 72;
            const double page_height = FPDF_GetPageHeight(page.get()) * 300 / 72;
            if (!std::isfinite(page_width) || !std::isfinite(page_height) || page_width <= 0 || page_height <= 0 || page_width > 40000 || page_height > 40000)
                throw std::runtime_error("Неверные размеры страницы PDF");
            const int width = static_cast<int>(std::ceil(page_width));
            const int height = static_cast<int>(std::ceil(page_height));
            if (width <= 0 || height <= 0 || static_cast<double>(width) * height > 25000000)
                throw std::runtime_error("Слишком большая страница PDF");
            std::unique_ptr<std::remove_pointer_t<FPDF_BITMAP>,decltype(&FPDFBitmap_Destroy)> bitmap(FPDFBitmap_Create(width,height,0),FPDFBitmap_Destroy);
            if (!bitmap) throw std::runtime_error("Не удалось растрировать страницу PDF");
            FPDFBitmap_FillRect(bitmap.get(),0,0,width,height,0xffffffff);
            FPDF_RenderPageBitmap(bitmap.get(),page.get(),0,0,width,height,0,FPDF_GRAYSCALE | FPDF_ANNOT);
            cv::Mat pixels(height,width,CV_8UC4,FPDFBitmap_GetBuffer(bitmap.get()),static_cast<size_t>(FPDFBitmap_GetStride(bitmap.get())));
            cv::Mat gray;
            cv::cvtColor(pixels,gray,cv::COLOR_BGRA2GRAY);
            consume(gray, index);
        }
        return;
    }
    if (extension(path) == ".tif" || extension(path) == ".tiff") {
        for (int frame = 0; frame < 10000; ++frame) {
            if (skip && skip(frame)) continue;
            std::vector<cv::Mat> image;
            if (!cv::imreadmulti(path.string(), image, frame, 1, cv::IMREAD_GRAYSCALE) || image.empty()) {
                if (frame == 0) throw std::runtime_error("Не удалось прочитать TIFF");
                break;
            }
            consume(image.front(), frame);
        }
        return;
    }
    if (skip && skip(0)) return;
    auto image = cv::imread(path.string(), cv::IMREAD_GRAYSCALE);
    if (image.empty()) throw std::runtime_error("Не удалось прочитать изображение");
    consume(image, 0);
}

static void save_image(const Path& path, const cv::Mat& image) {
    std::vector<unsigned char> encoded;
    if (!cv::imencode(".png", image, encoded)) throw std::runtime_error("Не удалось записать изображение");
    write_bytes(path, std::string(encoded.begin(), encoded.end()));
}

static void apply_overrides(Json& record, const Path& directory, const Path& data, bool identity_only) {
    const auto path = directory / "overrides" / (record.at("stem").get<std::string>() + ".json");
    if (!std::filesystem::exists(path)) return;
    const auto overrides = read_json(path);
    if (overrides.at("source_sha256") != record.at("source_sha256") || overrides.at("geometry_sha256") != file_digest(data / "geometry.json")) {
        record["problem"] = "manual_correction_requires_review"; return;
    }
    if (overrides.contains("identity")) { record["identity"] = overrides.at("identity"); record.erase("blank"); }
    if (identity_only) return;
    for (const auto& edit : overrides.value("edits",Json::array())) {
        const auto field = edit.at("field").get<std::string>();
        const auto index = edit.at("index").get<size_t>();
        if (!record.at("fields").contains(field) || record.at("fields").at(field).size() <= index) {
            record["problem"] = "manual_correction_requires_review"; return;
        }
        record["fields"][field][index] = edit.at("after");
    }
    record["corrections"] = overrides.value("edits",Json::array());
}

static std::set<std::string> completed_keys(const Path& directory) {
    const auto path = directory/"completed.json";
    return std::filesystem::exists(path) ? read_json(path).get<std::set<std::string>>() : std::set<std::string>{};
}

static bool session_ready(const Json& manifest, const Json& state) {
    const auto& linked = manifest.at("linking");
    const auto& protocol = manifest.at("protocol");
    bool ready = linked.at("ready").get<bool>() || (linked.at("chains").empty() && linked.at("problems").empty() && protocol.value("complete",false));
    ready = ready && manifest.at("problems").empty();
    for (const auto& record : manifest.at("pages")) if (record.contains("problem") && !record.contains("superseded_by")) ready = false;
    bool needs_protocol = linked.at("chains").empty();
    const auto codes = state.value("sheet_codes",Json::object());
    const auto sheets = state.value("sheets",Json::object());
    for (const auto& chain : linked.at("chains")) {
        const auto title = chain.at("title").get<std::string>();
        const auto owner = codes.value(title,title);
        const auto status = sheets.value(owner,"new");
        if (status == "identifying" || status == "unidentified") ready = false;
        if (status == "new" && state.value("anonymous_check",true)) {
            needs_protocol = true;
            if (!protocol.at("links").contains(title)) ready = false;
        }
    }
    if (needs_protocol && !protocol.at("problems").empty()) ready = false;
    return ready;
}

Json process_session(const Path& input, const Path& output, const Path& data,
                     const Json& initial_state, const std::string& work, Backend* backend, bool streaming) {
    SessionLock lock(output);
    if (std::filesystem::exists(output / "attempt.json")) throw std::runtime_error("Этот сеанс уже отправляли; создайте новый каталог");
    const auto acquisition = input/"acquisition.json";
    std::unique_ptr<SessionLock> capture;
    if (!streaming && std::filesystem::exists(acquisition)) {
        const auto status = read_json(acquisition).value("status","");
        if (status != "complete") return {{"ready",false},{"status","waiting_for_scanner"},{"acquisition",status}};
        capture = std::make_unique<SessionLock>(input);
        if (read_json(acquisition).value("status","") != "complete") return {{"ready",false},{"status","waiting_for_scanner"}};
    }
    const auto completed = completed_keys(output);
    Geometry geometry(data / "geometry.json");
    const auto limits = resources();
    cv::setNumThreads(static_cast<int>(limits.cv_threads));
    Json state = initial_state;
    std::string session_work = work.empty() ? state.value("work_id", "") : work;
    std::vector<Path> files;
    if (std::filesystem::is_directory(input)) {
        for (const auto& entry : std::filesystem::directory_iterator(input))
            if (entry.is_regular_file() && supported(entry.path())) files.push_back(std::filesystem::canonical(entry.path()));
        std::sort(files.begin(), files.end());
    } else if (supported(input)) files.push_back(std::filesystem::canonical(input));
    if (files.empty()) throw std::runtime_error("Нет файлов для обработки");
    std::string fingerprint = DE_BUILD_ID;
    fingerprint += file_digest(data / "geometry.json");
    for (const auto& entry : std::filesystem::directory_iterator(data / "models"))
        if (entry.is_regular_file()) fingerprint += entry.path().filename().string() + file_digest(entry.path());
    fingerprint = digest(fingerprint);
    Json manifest{{"version", 2}, {"work_id", session_work}, {"pages", Json::array()}, {"problems", Json::array()}, {"resources",limits.json()},{"input",std::filesystem::weakly_canonical(input).string()}};
    write_json(output / ".managed.json",{{"application","de-station"},{"version",2},{"input",std::filesystem::weakly_canonical(input).string()},{"work_id",session_work},{"initial_state",initial_state}});
    if (capture) manifest["acquisition_sha256"] = file_digest(acquisition);
    register_session(output);
    size_t index = 0;
    const auto resolutions = std::filesystem::exists(acquisition) ? read_json(acquisition).value("resolutions",Json::object()) : Json::object();
    std::mutex results_mutex;
    std::map<size_t,Json> records;
    TaskPool decoders(limits.page_workers,limits.queue_limit);
    for (const auto& file : files) {
        try {
            const auto source_hash = file_digest(file);
            const auto cached = [&](int frame) {
                const auto stem = digest(std::filesystem::absolute(file).string() + "\n" + source_hash + "\n" + std::to_string(frame));
                if (completed.contains(stem)) return true;
                const auto checkpoint = output / "pages" / (stem + ".json");
                try {
                    if (!std::filesystem::exists(checkpoint)) return false;
                    auto record = read_json(checkpoint);
                    if (record.value("pipeline","") != fingerprint || record.value("source_sha256","") != source_hash ||
                        !std::filesystem::exists(record.value("original","")) || file_digest(record.at("original")) != record.value("original_sha256","")) return false;
                    const auto image = record.value("image","");
                    if (!image.empty() && (!std::filesystem::exists(image) || file_digest(image) != record.value("image_sha256",""))) return false;
                    if (record.contains("scanned_identity")) record["identity"] = record.at("scanned_identity");
                    std::lock_guard guard(results_mutex); records[++index] = std::move(record); return true;
                } catch (const std::exception&) { return false; }
            };
            input_pages(file, [&](const cv::Mat& source, int frame) {
                const size_t ordinal = ++index;
                const auto stem = digest(std::filesystem::absolute(file).string() + "\n" + source_hash + "\n" + std::to_string(frame));
                const auto checkpoint = output / "pages" / (stem + ".json");
                if (source.total() > 50000000) throw std::runtime_error("Размер превышает 50 Мп; нужны бланки 300 или 600 DPI");
                cv::Mat image = source.clone();
                decoders.submit([&,image,file,frame,stem,ordinal,source_hash,checkpoint](size_t) {
                    const auto started = std::chrono::steady_clock::now();
                    Json record{{"source",std::filesystem::absolute(file).string()},{"source_sha256",source_hash},
                                {"frame",frame},{"stem",stem},{"pipeline",fingerprint},{"identity",Identity().json()},{"fields",Json::object()}};
                    record["capture_dpi"] = resolutions.value(file.filename().string(),300);
                    try {
                        if (image.total() > 50000000) throw std::runtime_error("Скан превышает ограничение размера");
                        const auto original = std::filesystem::absolute(output / "original" / (stem + ".png"));
                        save_image(original,image);
                        record["original"] = original.string(); record["original_sha256"] = file_digest(original);
                        if (blank_page(image)) { record["blank"] = true; record["identity"] = Identity().json(); }
                        else {
                            const auto quick = quick_codes(image,geometry);
                            auto identity = quick;
                            Alignment aligned;
                            if (identity.valid() && !identity.barcodes.empty()) aligned = align_page(image,geometry,identity.type,false);
                            if (!aligned.valid()) {
                                aligned = align_page(image,geometry);
                                identity = decode_codes(image,aligned,geometry);
                            }
                            if (quick.conflict || (!quick.code.empty() && !identity.code.empty() && quick.code != identity.code) ||
                                (quick.valid() && identity.valid() && (quick.type != identity.type || quick.work != identity.work)))
                                identity.conflict = true;
                            record["scanned_identity"] = record["identity"] = identity.json(); record["alignment"] = aligned.json();
                            if (identity.type.empty() && aligned.matched < 3) record["not_form"] = true;
                            if (aligned.valid() && (identity.type.empty() || aligned.layout == identity.type)) {
                                const auto canonical = std::filesystem::absolute(output / "aligned" / (stem + ".png"));
                                save_image(canonical,aligned.image);
                                record["image"] = canonical.string(); record["image_sha256"] = file_digest(canonical);
                                record["geometric_type"] = aligned.layout;
                                if (identity.valid() && image.total() > static_cast<size_t>(geometry.size().area()) * 2) {
                                    cv::Mat reduced;
                                    cv::resize(image,reduced,{},0.5,0.5,cv::INTER_AREA);
                                    save_image(original,reduced);
                                    record["original_sha256"] = file_digest(original);
                                }
                            }
                        }
                    } catch (const std::exception& error) { record["problem"] = error.what(); }
                    record["milliseconds"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
                    write_json(checkpoint,record);
                    std::lock_guard guard(results_mutex); records[ordinal] = std::move(record);
                });
            },cached);
        } catch (const std::exception& error) {
            std::lock_guard guard(results_mutex);
            manifest["problems"].push_back({{"source",file.string()},{"reason",error.what()}});
        }
    }
    decoders.finish();
    for (auto& [ordinal,record] : records) {
        apply_overrides(record,output,data,true);
        if (!record.value("blank",false) && record.contains("identity")) {
            auto identity = Page::from_json(record).identity;
            if (identity.valid()) {
                if (session_work.empty()) session_work = identity.work;
                else if (session_work != identity.work) { identity.conflict = true; record["identity"] = identity.json(); }
            }
        }
        manifest["pages"].push_back(std::move(record));
    }
    manifest["work_id"] = session_work;
    if (state.empty() && backend && !session_work.empty()) {
        try { state = backend->request("GET", "/works/" + session_work + "/scan-state"); }
        catch (const std::exception& error) { manifest["network_problem"] = error.what(); }
    }
    if (!state.empty() && state.value("work_id", "") != session_work) throw std::runtime_error("Состояние сервера относится к другой работе");
    write_json(output / "state.json", state);
    std::map<std::string, std::set<std::string>> observed;
    for (const auto& record : manifest["pages"]) {
        const auto page = Page::from_json(record);
        if (page.identity.valid()) observed[page.identity.code].insert(page.identity.type);
    }
    std::vector<std::unique_ptr<Recognition>> recognizers(limits.recognition_workers);
    TaskPool readers(limits.recognition_workers,std::max<size_t>(2,limits.recognition_workers));
    for (auto& record : manifest["pages"]) {
        if (record.value("blank",false)) continue;
        auto page = Page::from_json(record);
        recover_identity(page.identity,state,session_work,observed[page.identity.code]);
        if (!page.identity.valid() && !page.identity.conflict && page.identity.type.empty() && page.identity.barcodes.size() == 1 &&
            !session_work.empty() && state.contains("sheet_types") && state.at("sheet_types").contains(page.identity.code) &&
            record.contains("image") && std::filesystem::exists(data / "models" / "side.json")) {
            try {
            const auto image = cv::imread(record.at("image").get<std::string>(),cv::IMREAD_GRAYSCALE);
            const double back = side_probability(image,read_json(data / "models" / "side.json"));
            std::vector<std::string> candidates;
            for (const auto& value : state.at("sheet_types").at(page.identity.code)) {
                const auto type = value.get<std::string>();
                if ((type == "blan2" && back >= .98) || (type != "blan2" && back <= .02)) candidates.push_back(type);
            }
            if (candidates.size() == 1 && geometry.known(candidates[0])) {
                const auto original = cv::imread(record.at("original").get<std::string>(),cv::IMREAD_GRAYSCALE);
                const auto fit = align_page(original,geometry,candidates[0],false);
                if (fit.valid() && fit.matched >= fit.expected-1 && fit.residual < 3) {
                    page.identity.type = candidates[0]; page.identity.work = session_work; page.identity.source = "barcode+backend+neural-side";
                    record["side_probability"] = back;
                }
            }
            } catch (const std::exception& error) { record["side_problem"] = error.what(); }
        }
        record["identity"] = page.identity.json();
        if (!page.identity.valid() || !geometry.known(page.identity.type)) {
            record["problem"] = page.identity.conflict ? "ambiguous_identity" : "unreadable_identity"; continue;
        }
        if (record.value("recognized_type","") == page.identity.type && !record.contains("problem")) continue;
        readers.submit([&,target=&record,page](size_t worker) {
            auto& current = *target;
            try {
                Alignment aligned;
                const bool cached_geometry = current.value("geometric_type","") == page.identity.type && current.contains("image");
                if (cached_geometry) {
                    aligned.image = cv::imread(current.at("image").get<std::string>(),cv::IMREAD_GRAYSCALE);
                    aligned.layout = page.identity.type; aligned.matched = current.at("alignment").at("matched");
                    aligned.expected = current.at("alignment").at("expected"); aligned.residual = current.at("alignment").at("residual");
                } else {
                    const auto original = cv::imread(current.at("original").get<std::string>(),cv::IMREAD_GRAYSCALE);
                    aligned = align_page(original,geometry,page.identity.type,false);
                }
                if (!aligned.valid()) throw std::runtime_error("Тип листа не подтверждён маркерами");
                if (page.identity.source != "qr" && aligned.expected > aligned.matched+1)
                    throw std::runtime_error("Недостаточно маркеров для восстановления типа");
                if (page.identity.source != "qr" && current.at("alignment").value("matched",0) > aligned.matched)
                    throw std::runtime_error("Другая раскладка лучше соответствует скану");
                const auto path = std::filesystem::absolute(output / "aligned" / (current.at("stem").get<std::string>() + ".png"));
                if (!cached_geometry) save_image(path,aligned.image);
                current["image"] = path.string(); current["image_sha256"] = file_digest(path);
                current["alignment"] = aligned.json();
                if (!recognizers[worker]) recognizers[worker] = std::make_unique<Recognition>(data / "models");
                current["fields"] = recognizers[worker]->page(aligned.image,geometry,page.identity.type);
                current["recognized_type"] = page.identity.type; current.erase("problem");
            } catch (const std::exception& error) { current["problem"] = error.what(); }
            write_json(output / "pages" / (current.at("stem").get<std::string>() + ".json"),current);
        });
    }
    readers.finish();
    std::map<std::string,std::string> rescanned;
    for (const auto& record : manifest["pages"]) {
        const auto id = Page::from_json(record).identity;
        if (!id.valid()) continue;
        const auto key = id.work+":"+id.code+":"+id.type;
        rescanned[key] = record.at("stem");
    }
    for (auto& record : manifest["pages"]) {
        record.erase("superseded_by");
        const auto id = Page::from_json(record).identity;
        const auto key = id.work+":"+id.code+":"+id.type;
        if (id.valid() && rescanned.contains(key) && record.at("stem") != rescanned.at(key))
            record["superseded_by"] = rescanned.at(key);
    }
    for (auto& record : manifest["pages"]) {
        const auto source = record.value("image",record.value("original",""));
        if (!source.empty() && !record.value("blank",false)) {
            const auto preview = std::filesystem::absolute(output / "preview" / (record.at("stem").get<std::string>() + ".png"));
            const auto source_hash=file_digest(source);
            if (!std::filesystem::exists(preview) || record.value("preview_source_hash","")!=source_hash) {
                auto image = cv::imread(source,cv::IMREAD_GRAYSCALE);
                if (!image.empty()) {
                    cv::Mat small;
                    cv::resize(image,small,cv::Size(),std::min(1.0,240.0/image.cols),std::min(1.0,240.0/image.cols),cv::INTER_AREA);
                    save_image(preview,small);
                    record["preview_source_hash"]=source_hash;
                }
            }
            if (std::filesystem::exists(preview)) record["preview"] = preview.string();
        }
        apply_overrides(record,output,data,false);
        const auto checkpoint = output / "pages" / (record.at("stem").get<std::string>() + ".json");
        if (!std::filesystem::exists(checkpoint) || read_json(checkpoint) != record) write_json(checkpoint,record);
    }
    std::vector<Page> pages;
    for (const auto& record : manifest["pages"])
        if (!record.contains("problem") && !record.contains("superseded_by") && !record.value("blank",false)) pages.push_back(Page::from_json(record));
    const auto book = read_json(data / "ids.json");
    const auto linked = link_pages(pages, geometry, book, read_json(data / "reserve.json"), state);
    manifest["linking"] = linked;
    manifest["protocol"] = protocol_links(pages, linked.at("chains"),completed,book,state);
    manifest["ready"] = session_ready(manifest,state);
    write_json(output / "session.json", manifest);
    return {{"work_id", session_work}, {"pages", index}, {"ready", manifest.at("ready")},
            {"chains", linked.at("chains").size()}, {"session", std::filesystem::absolute(output / "session.json").string()}};
}

static Json correct_cells(const Path& directory, const Path& data, const std::string& stem,
                          const std::string& field, const std::vector<std::pair<size_t,std::string>>& edits) {
    SessionLock lock(directory);
    if (std::filesystem::exists(directory/"attempt.json")) throw std::runtime_error("Нельзя менять отправляемый сеанс");
    auto manifest=read_json(directory/"session.json"); bool found=false;
    for (auto& record : manifest["pages"]) if (record.at("stem")==stem) {
        auto& cells=record.at("fields").at(field); Json changes=Json::array();
        for (const auto& [index,symbol] : edits) {
            if (index>=cells.size() || letters(symbol).size()>1) throw std::runtime_error("Неверная ячейка или символ");
            const auto old=cells.at(index);
            if (!symbol.empty() && !old.at("probs").contains(symbol) && !decimal(symbol,1)) throw std::runtime_error("Символ отсутствует в алфавите поля");
            Cell corrected; corrected.empty=symbol.empty(); if (!symbol.empty()) corrected.probs[symbol]=1;
            cells[index]=corrected.json(); changes.push_back({{"field",field},{"index",index},{"before",old},{"after",cells[index]}});
        }
        if (cells.size()==13) {
            std::string number; bool any=false;
            for (const auto& cell : cells) {
                if (cell.value("empty",false)) continue;
                double best=-1; std::string digit;
                for (auto it=cell.at("probs").begin();it!=cell.at("probs").end();++it) if (it.value().get<double>()>best) { best=it.value().get<double>(); digit=it.key(); }
                any=true; number+=digit;
            }
            const auto ids=read_json(data/"ids.json").get<std::vector<std::string>>();
            if (any && (number.size()!=13 || std::find(ids.begin(),ids.end(),number)==ids.end())) throw std::runtime_error("Номер отсутствует в ids.json; исправьте поле целиком");
        }
        const auto path=directory / "overrides" / (stem+".json");
        auto overrides=std::filesystem::exists(path) ? read_json(path) : Json{{"edits",Json::array()}};
        overrides["source_sha256"]=record.at("source_sha256"); overrides["geometry_sha256"]=file_digest(data/"geometry.json");
        for (const auto& change : changes) overrides["edits"].push_back(change);
        write_json(path,overrides); record["corrections"]=overrides.at("edits"); write_json(directory / "pages" / (stem+".json"),record); found=true; break;
    }
    if (!found) throw std::runtime_error("Страница не найдена");
    std::vector<Page> pages;
    for (const auto& record : manifest.at("pages"))
        if (!record.contains("problem") && !record.contains("superseded_by") && !record.value("blank",false)) pages.push_back(Page::from_json(record));
    Geometry geometry(data / "geometry.json");
    const auto state = read_json(directory/"state.json");
    const auto book = read_json(data/"ids.json");
    manifest["linking"] = link_pages(pages,geometry,book,read_json(data/"reserve.json"),state);
    manifest["protocol"] = protocol_links(pages,manifest.at("linking").at("chains"),completed_keys(directory),book,state);
    manifest.erase("status");
    manifest["ready"] = session_ready(manifest,state);
    write_json(directory / "session.json",manifest);
    return {{"ready",manifest.at("ready")},{"linking",manifest.at("linking")},{"protocol",manifest.at("protocol")}};
}

Json correct_symbol(const Path& directory,const Path& data,const std::string& stem,const std::string& field,size_t index,const std::string& symbol) {
    return correct_cells(directory,data,stem,field,{{index,symbol}});
}
Json correct_field(const Path& directory,const Path& data,const std::string& stem,const std::string& field,const std::string& value) {
    const auto manifest=read_json(directory/"session.json");
    auto page=std::find_if(manifest.at("pages").begin(),manifest.at("pages").end(),[&](const auto& record) { return record.at("stem")==stem; });
    if (page==manifest.at("pages").end() || !page->at("fields").contains(field)) throw std::runtime_error("Поле не найдено");
    const auto count=page->at("fields").at(field).size();
    if (!value.empty() && (!decimal(value,count) || value.size()!=count)) throw std::runtime_error("Неверное количество цифр");
    std::vector<std::pair<size_t,std::string>> edits;
    for (size_t i=0;i<count;++i) edits.emplace_back(i,value.empty() ? "" : value.substr(i,1));
    return correct_cells(directory,data,stem,field,edits);
}

Json identify_page(const Path& directory, const Path& data, const std::string& stem,
                   const std::string& type, const std::string& code, Backend* backend) {
    Path input;
    Json state;
    std::string work;
    {
        SessionLock lock(directory);
        if (std::filesystem::exists(directory / "attempt.json")) throw std::runtime_error("Нельзя менять отправляемый сеанс");
        const Geometry geometry(data / "geometry.json");
        if (!geometry.known(type) || !decimal(code,13)) throw std::runtime_error("Неверный тип или номер бланка");
        const auto ids = read_json(data/"ids.json").get<std::vector<std::string>>();
        if (std::find(ids.begin(),ids.end(),code) == ids.end()) throw std::runtime_error("Номер отсутствует в ids.json");
        const auto manifest = read_json(directory / "session.json");
        input = manifest.at("input").get<std::string>(); work = manifest.at("work_id");
        if (work.empty()) throw std::runtime_error("Сначала укажите работу при обработке");
        state = read_json(directory / "state.json");
        const auto issued = state.value("sheet_types",Json::object());
        if (!issued.contains(code) || (issued.at(code).value("front","") != type && issued.at(code).value("back","") != type))
            throw std::runtime_error("Бланк с таким номером и типом не найден в выбранной работе");
        bool found = false;
        for (const auto& record : manifest.at("pages")) if (record.at("stem") == stem) {
            const auto path = directory / "overrides" / (stem + ".json");
            auto overrides = std::filesystem::exists(path) ? read_json(path) : Json{{"edits",Json::array()}};
            overrides["source_sha256"] = record.at("source_sha256");
            overrides["geometry_sha256"] = file_digest(data / "geometry.json");
            overrides["identity_before"] = record.at("identity");
            overrides["identity"] = Identity{type,code,work,"operator",{},false}.json();
            if (record.at("identity").value("type","") != type) overrides["edits"] = Json::array();
            write_json(path,overrides); found = true; break;
        }
        if (!found) throw std::runtime_error("Страница не найдена");
    }
    return process_session(input,directory,data,state,work,backend);
}

struct PdfPayload { std::string encoded, sha256; };

static PdfPayload encoded_pdf(const std::vector<cv::Mat>& pages, const std::string& title) {
    const auto pdf = image_pdf(pages, title);
    return {base64(std::vector<unsigned char>(pdf.begin(),pdf.end())),digest(pdf)};
}

static Json build_outbox(const Path& directory, const Geometry& geometry, const Json& state, const Json& grading) {
    const auto session = read_json(directory / "session.json");
    const auto work = session.at("work_id").get<std::string>();
    if (work.empty() || state.value("work_id", "") != work) throw std::runtime_error("Нужно актуальное состояние этой работы");
    if (session.value("status","") == "partial") return {{"ready",false},{"status","resume_required"}};
    const auto acquisition = Path(session.at("input").get<std::string>())/"acquisition.json";
    if (std::filesystem::exists(acquisition) && (read_json(acquisition).value("status","") != "complete" ||
        file_digest(acquisition) != session.value("acquisition_sha256",""))) {
        std::filesystem::remove(directory/"outbox.json");
        return {{"ready",false},{"status","waiting_for_scanner"}};
    }
    std::vector<Page> pages;
    Json problems = session.at("problems");
    for (const auto& value : session.at("pages")) {
        if (value.value("blank",false) || value.contains("superseded_by")) continue;
        if (value.contains("problem")) problems.push_back({{"reason",value.at("problem")},{"code",value.at("identity").value("code","")},{"stem",value.at("stem")}});
        else {
            auto page = Page::from_json(value);
            const auto stem = value.at("stem").get<std::string>();
            const auto expected = std::filesystem::absolute(directory / "aligned" / (stem+".png"));
            if (stem.size() != 64 || stem.find_first_not_of("0123456789abcdef") != std::string::npos ||
                page.image.lexically_normal() != expected.lexically_normal() ||
                std::filesystem::is_symlink(expected) || !std::filesystem::is_regular_file(expected) ||
                file_digest(expected) != value.value("image_sha256","")) {
                std::filesystem::remove(directory/"outbox.json");
                throw std::runtime_error("Повреждён выровненный скан. Повторите resume для восстановления");
            }
            recover_identity(page.identity,state,work,{});
            if (!page.identity.valid()) problems.push_back({{"reason","invalid_identity"},{"code",page.identity.code}});
            pages.push_back(std::move(page));
        }
    }
    Json first = Json::array(), second = Json::array(), annotations = Json::object();
    const bool single_round = state.value("expected_rounds",2) == 1 && state.value("has_written_part",true);
    std::map<std::string, const Page*> by_side;
    for (const auto& page : pages) {
        if (page.identity.type == "prtcl") continue;
        const auto key = page.identity.code + ":" + page.identity.type;
        if (by_side.contains(key)) problems.push_back({{"reason", "duplicate_side"}, {"code", page.identity.code}});
        by_side[key] = &page;
    }
    const auto owners = state.value("sheet_codes", Json::object());
    const auto sheets = state.value("sheets", Json::object());
    auto owner = [&](const std::string& code) {
        return owners.value(code, code);
    };
    auto round = [&](const std::string& code) {
        return sheets.value(owner(code), "new");
    };
    for (const auto& page : pages) {
        const auto& id = page.identity;
        const auto status = round(id.code);
        if (status == "second") { problems.push_back({{"reason","already_completed_sheet"},{"code",id.code}}); continue; }
        if (status == "identifying" || status == "unidentified") {
            problems.push_back({{"reason", "backend_identity_pending"}, {"code", id.code}}); continue;
        }
        if (status != "new" && status != "first") {
            problems.push_back({{"reason", "unknown_backend_sheet_state"}, {"code",id.code}}); continue;
        }
        if (status == "first" || (status == "new" && single_round)) {
            if (!state.value("has_written_part",true)) { problems.push_back({{"reason","no_second_round_for_work"},{"code",id.code}}); continue; }
            if (geometry.title(id.type)) {
                if (!grading.contains("task_count")) problems.push_back({{"code",id.code},{"reason","grading_configuration_unavailable"}});
                auto result = verdicts(page, grading, &geometry);
                for (const auto& issue : result.at("problems")) problems.push_back({{"code", id.code}, {"reason", issue}});
                result.erase("problems");
                if (!result.at("verdict_points").empty()) second.push_back(std::move(result));
            }
            if (status != "first" || !state.value("red_marks_important",true)) continue;
            const Json* raw_area = nullptr;
            if (geometry.data().contains(id.type) && geometry.data().at(id.type).contains("solution_area")) raw_area = &geometry.data().at(id.type).at("solution_area");
            else if (id.type == "blan1" || id.type == "blan2") raw_area = &geometry.data().at("solution_area");
            if (raw_area) {
                const auto baseline_path = directory / "baseline" / (id.code + "-" + id.type + ".png");
                if (!std::filesystem::exists(baseline_path)) {
                    problems.push_back({{"reason", "missing_first_scan_for_annotations"}, {"code", id.code}, {"side", id.type}}); continue;
                }
                try {
                    auto baseline = cv::imread(baseline_path.string(), cv::IMREAD_GRAYSCALE);
                    auto current = cv::imread(page.image.string(), cv::IMREAD_GRAYSCALE);
                    const int x1 = (*raw_area)[0], y1 = (*raw_area)[1], x2 = (*raw_area)[2], y2 = (*raw_area)[3];
                    auto overlay = annotation_difference(baseline, current, {x1, y1, x2 - x1, y2 - y1});
                    std::vector<unsigned char> bytes;
                    if (!cv::imencode(".png", overlay, bytes)) throw std::runtime_error("Ошибка сохранения пометок");
                    annotations[id.code + ":" + id.type] = base64(bytes);
                } catch (const std::exception& error) { problems.push_back({{"code", id.code}, {"reason", error.what()}}); }
            }
        }
    }
    const auto export_image = [&](const Page& page) {
        auto image = cv::imread(page.image.string(),cv::IMREAD_GRAYSCALE);
        if (image.empty()) throw std::runtime_error("Не удалось прочитать выровненный скан");
        suppress_grid(image,geometry,page.identity.type);
        return image;
    };
    std::set<std::string> chain_codes;
    for (const auto& chain : session.at("linking").at("chains")) {
        const auto title = chain.at("title").get<std::string>();
        if (round(title) != "new") continue;
        if (!chain.at("ready").get<bool>()) { problems.push_back({{"reason", "chain_incomplete"}, {"code", title}}); continue; }
        const Page* front = nullptr;
        for (const auto& page : pages) if (page.identity.code == title && geometry.title(page.identity.type)) front = &page;
        if (!front) throw std::runtime_error("Нет лица регистрационного листа");
        std::vector<cv::Mat> images;
        std::vector<std::string> codes;
        images.push_back(export_image(*front));
        auto append = [&](const std::string& code, const std::string& side) {
            const auto key = code + ":" + side;
            if (!by_side.contains(key)) throw std::runtime_error("Нет стороны " + key);
            images.push_back(export_image(*by_side.at(key)));
            codes.push_back(code); chain_codes.insert(key);
        };
        append(title, "blan2"); chain_codes.insert(title + ":" + front->identity.type);
        for (const auto& code : chain.at("blanks")) {
            append(code.get<std::string>(), "blan1"); append(code.get<std::string>(), "blan2");
        }
        const auto pdf = encoded_pdf(images,front->identity.type);
        Json entry{{"titul_code",title},{"blank_codes",codes},{"recognized",Json::object()},
                   {"scan_pdf_base64",pdf.encoded},{"_scan_sha256",pdf.sha256}};
        if (state.value("anonymous_check", true)) {
            const auto& links = session.at("protocol").at("links");
            if (!links.contains(title)) { problems.push_back({{"reason", "protocol_link_missing"}, {"code", title}}); continue; }
            entry["work_number"] = links.at(title).at("work_number");
            entry["protocol_code"] = links.at(title).at("protocol_code");
            const auto attendance = links.at(title).value("attendance", "");
            if (!attendance.empty()) entry["attendance"] = attendance;
        }
        first.push_back(std::move(entry));
    }
    std::map<std::string,std::vector<cv::Mat>> protocols;
    for (const auto& page : pages) {
        if (round(page.identity.code) != "new") continue;
        if (page.identity.type == "prtcl") {
            protocols[page.identity.code].push_back(cv::imread(page.image.string(),cv::IMREAD_GRAYSCALE));
        } else if (!chain_codes.contains(page.identity.code + ":" + page.identity.type))
            problems.push_back({{"reason", "unassigned_page"}, {"code", page.identity.code}});
    }
    for (const auto& [code,images] : protocols) {
        const auto pdf = encoded_pdf(images,"prtcl");
        first.push_back({{"kind","protocol"},{"titul_code",code},{"scan_pdf_base64",pdf.encoded},{"_scan_sha256",pdf.sha256}});
    }
    if (!first.empty() && state.value("anonymous_check", true)) {
        for (const auto& entry : session.at("protocol").at("absent")) first.push_back(entry);
        for (const auto& problem : session.at("protocol").at("problems")) problems.push_back(problem);
    }
    std::set<std::string> blocked, used, shared, sent_rows, selected_protocols;
    bool protocol_error = false;
    for (const auto& issue : problems) {
        const auto code = issue.value("code","");
        const auto reason = issue.value("reason","");
        if (reason == "protocol_missing_or_uncertain" || reason == "protocol_ambiguous") {
            shared.insert(code);
            continue;
        }
        if (!code.empty()) blocked.insert(code);
        else if (reason.starts_with("protocol_") || reason == "absent_with_registration") protocol_error = true;
    }
    const auto& protocol = session.at("protocol");
    for (const auto& chain : session.at("linking").at("chains")) {
        const auto title = chain.at("title").get<std::string>();
        if (round(title) != "new") continue;
        if (!chain.at("ready").get<bool>()) blocked.insert(title);
        for (const auto& child : chain.at("blanks"))
            if (blocked.contains(child.get<std::string>()) || round(child) != "new") blocked.insert(title);
        if (state.value("anonymous_check",true) && protocol.at("links").contains(title)) {
            const auto code = protocol.at("links").at(title).at("protocol_code").get<std::string>();
            if (blocked.contains(code) || protocol_error || !protocols.contains(code)) blocked.insert(title);
            if (blocked.contains(title)) shared.insert(code);
        }
    }
    if (!blocked.empty() && problems.empty()) problems.push_back({{"reason","inconsistent_chain_state"}});
    if (!problems.empty()) {
        Json accepted = Json::array();
        for (auto& entry : first) {
            if (entry.value("kind","") == "protocol" || !entry.contains("titul_code")) continue;
            const auto title = entry.at("titul_code").get<std::string>();
            if (blocked.contains(title)) continue;
            used.insert(title);
            for (const auto& code : entry.at("blank_codes")) used.insert(code.get<std::string>());
            if (entry.contains("protocol_code")) selected_protocols.insert(entry.at("protocol_code"));
            accepted.push_back(std::move(entry));
        }
        for (auto& entry : first) {
            if (entry.is_null()) continue;
            if (entry.value("kind","") == "protocol") {
                const auto code = entry.at("titul_code").get<std::string>();
                if (!selected_protocols.contains(code)) continue;
                if (!shared.contains(code)) used.insert(code);
            } else if (entry.contains("titul_code") || !selected_protocols.contains(entry.value("protocol_code",""))) continue;
            accepted.push_back(std::move(entry));
        }
        first = std::move(accepted);
        Json grades = Json::array(), marks = Json::object();
        const auto excluded = blocked;
        for (const auto& code : excluded) blocked.insert(owner(code));
        for (auto& entry : second) {
            const auto code = entry.at("titul_code").get<std::string>();
            if (round(code) == "first" && !blocked.contains(owner(code))) used.insert(code);
            if (used.contains(code)) grades.push_back(std::move(entry));
        }
        for (const auto& [key,value] : annotations.items()) {
            const auto code = key.substr(0,key.find(':'));
            if (!blocked.contains(owner(code))) { marks[key] = value; used.insert(code); }
        }
        second = std::move(grades);
        annotations = std::move(marks);
    }
    for (const auto& entry : first) if (entry.contains("protocol_code") && entry.contains("work_number"))
        sent_rows.insert(digest(entry.at("protocol_code").get<std::string>()+":"+std::to_string(entry.at("work_number").get<int>())));
    Json sent = Json::array(), remaining = Json::array();
    for (const auto& record : session.at("pages")) {
        const auto code = record.at("identity").value("code","");
        if (problems.empty() || record.value("blank",false) || ((!record.contains("problem") || record.contains("superseded_by")) && used.contains(code))) sent.push_back(record.at("stem"));
        else remaining.push_back(record.at("stem"));
    }
    const bool ready = !sent.empty() && (!first.empty() || !second.empty() || !annotations.empty());
    Json outbox{{"work_id",work},{"session_sha256",file_digest(directory / "session.json")},{"native_single_round",single_round},
                {"ready",ready},{"sent_stems",sent},{"remaining",remaining},{"sent_rows",sent_rows},
                {"first", {{"entries", first}}}, {"second", {{"entries", second}, {"annotations", annotations}}}, {"problems", problems}};
    write_json(directory / "outbox.json", outbox);
    return {{"ready", outbox.at("ready")},{"remaining",remaining}, {"first", first.size()}, {"second", second.size()},
            {"annotations", annotations.size()}, {"problems", problems}, {"outbox", std::filesystem::absolute(directory / "outbox.json").string()}};
}

Json make_outbox(const Path& directory, const Geometry& geometry, const Json& state, const Json& grading) {
    SessionLock lock(directory);
    if (std::filesystem::exists(directory / "attempt.json")) throw std::runtime_error("Пакет уже передаётся; используйте продолжение отправки");
    return build_outbox(directory,geometry,state,grading);
}

Json prepare_session(const Path& directory, const Path& data, Backend* backend) {
    SessionLock lock(directory);
    if (std::filesystem::exists(directory / "attempt.json")) throw std::runtime_error("Пакет уже передаётся; используйте продолжение отправки");
    const auto manifest = read_json(directory / "session.json");
    const auto work = manifest.at("work_id").get<std::string>();
    if (work.empty()) throw std::runtime_error("Не определена работа");
    Geometry geometry(data / "geometry.json");
    Json state, grading = Json::object();
    if (!backend) {
        state = read_json(directory / "state.json");
        if (std::filesystem::exists(directory / "grading.json")) grading = read_json(directory / "grading.json");
    } else {
        state = backend->request("GET","/works/" + work + "/scan-state");
        grading = backend->request("GET","/works/" + work + "/grading-config");
        write_json(directory / "state.json",state); write_json(directory / "grading.json",grading);
        for (const auto& record : manifest.at("pages")) {
            if (record.contains("problem") || record.value("blank",false)) continue;
            const auto page = Page::from_json(record);
            const auto& id = page.identity;
            const auto owner = state.value("sheet_codes",Json::object()).value(id.code,id.code);
            if (state.value("sheets",Json::object()).value(owner,"new") != "first" || !state.value("red_marks_important",true)) continue;
            const bool solution = id.type == "blan1" || id.type == "blan2" ||
                (geometry.data().contains(id.type) && geometry.data().at(id.type).contains("solution_area"));
            if (!solution) continue;
            const auto bytes = backend->download("/works/" + work + "/blanks/" + id.code + "/scan-image?side=" + id.type);
            write_bytes(directory / "baseline" / (id.code + "-" + id.type + ".png"),bytes);
        }
    }
    return build_outbox(directory,geometry,state,grading);
}

Json resume_session(const Path& directory, const Path& data, Backend* backend) {
    if (std::filesystem::exists(directory / "attempt.json")) {
        if (!backend) return {{"ready",false},{"status","login_required"}};
        return deliver_session(directory,*backend);
    }
    if (!std::filesystem::exists(directory / ".managed.json") && std::filesystem::exists(directory / "acquisition.json")) {
        Path processing;
        {
            SessionLock lock(directory);
            auto acquisition = read_json(directory / "acquisition.json");
            if (acquisition.value("status","") != "complete") return {{"ready",false},{"status","scanner_recovery_required"},{"acquisition",acquisition}};
            if (acquisition.value("files",Json::array()).empty()) return {{"status","empty_acquisition"},{"ready",false}};
            const auto active = acquisition.value("active_session","");
            if (!active.empty()) {
                const Path name(active);
                if (!name.parent_path().empty() || !active.starts_with("session-")) throw std::runtime_error("Неверный каталог обработки в журнале");
                processing = directory / name;
                if (std::filesystem::exists(processing / "attempt.json") && read_json(processing / "attempt.json").value("status","") == "delivered") processing.clear();
            }
            if (processing.empty()) {
                const auto base = "session-" + std::to_string(acquisition.value("last_index",0));
                processing = directory / base;
                for (size_t suffix = 1; std::filesystem::exists(processing); ++suffix) processing = directory / (base + "-" + std::to_string(suffix));
                acquisition["active_session"] = processing.filename().string();
                write_json(directory / "acquisition.json",acquisition);
            }
        }
        if (std::filesystem::exists(processing / ".managed.json")) return resume_session(processing,data,backend);
        const auto processed = process_session(directory,processing,data,Json::object(),"",backend);
        if (!backend || !processed.contains("pages")) return processed;
        const auto prepared = prepare_session(processing,data,backend);
        if (!prepared.at("ready").get<bool>()) return prepared;
        return deliver_session(processing,*backend);
    }
    const auto managed = read_json(directory / ".managed.json");
    if (managed.value("application","") != "de-station" || !managed.contains("input")) throw std::runtime_error("Нет данных для восстановления обработки");
    const auto state = backend ? Json::object() : (std::filesystem::exists(directory / "state.json") ? read_json(directory / "state.json") : managed.value("initial_state",Json::object()));
    const auto processed = process_session(managed.at("input").get<std::string>(),directory,data,state,managed.value("work_id",""),backend);
    if (!backend || !processed.contains("pages")) return processed;
    const auto prepared = prepare_session(directory,data,backend);
    if (!prepared.at("ready").get<bool>()) return prepared;
    return deliver_session(directory,*backend);
}

Json trial_scan(const Path& input, const Path& output, const Path& data) {
    ensure_directory(output);
    std::vector<Path> files;
    for (const auto& entry : std::filesystem::directory_iterator(input))
        if (entry.is_regular_file() && supported(entry.path())) files.push_back(entry.path());
    std::sort(files.begin(),files.end());
    std::vector<cv::Mat> images;
    for (const auto& file : files) input_pages(file,[&](const cv::Mat& image,int) {
        if (images.size() >= 20) throw std::runtime_error("Для апробации достаточно одного двустороннего листа");
        images.push_back(image.clone());
    });
    if (images.empty()) throw std::runtime_error("Сканер не передал изображения");
    const auto pdf = std::filesystem::absolute(output / "trial.pdf");
    write_bytes(pdf,image_pdf(images,"trial"));
    try {
        process_session(input,output,data,Json::object(),"",nullptr,false);
        const auto manifest = read_json(output / "session.json");
        const auto book = read_json(data / "ids.json").get<std::vector<std::string>>();
        const auto expected = std::find_if(book.begin(),book.end(),[](const auto& code) {return std::set<char>(code.begin(),code.end()).size() == 10;});
        int qr = 0, barcodes = 0, centered = 0, handwritten = 0, forms = 0;
        for (const auto& page : manifest.at("pages")) {
            if (page.value("blank",false)) continue;
            ++forms;
            const auto identity = page.at("identity");
            qr += identity.value("source","") == "qr" && !identity.value("conflict",false);
            barcodes += identity.value("barcodes",Json::array()).size() == 1 && !identity.value("conflict",false);
            const auto alignment = page.value("alignment",Json::object());
            centered += alignment.value("matched",0) >= alignment.value("expected",99)-1 && alignment.value("residual",99.0) < 3;
            if (page.contains("fields") && page.at("fields").contains("next")) {
                std::string number;
                double minimum = 1;
                for (const auto& cell : page.at("fields").at("next")) {
                    const auto probabilities = cell.value("probs",Json::object());
                    std::string best; double chance = 0;
                    for (auto it = probabilities.begin(); it != probabilities.end(); ++it) if (it.value().get<double>() > chance) {best = it.key(); chance = it.value();}
                    number += best; minimum = std::min(minimum,chance);
                }
                handwritten += number.size() == 13 && minimum >= .65 && std::find(book.begin(),book.end(),number) != book.end() &&
                    (identity.value("work","") != "11111111-1111-4111-8111-111111111111" || (expected != book.end() && number == *expected));
            }
        }
        const bool success = images.size() == 2 && forms == 2 && qr == forms && barcodes == forms && centered == forms && handwritten > 0;
        const std::string message = std::string(images.size() == 2 ? "Обе стороны получены. " : "Проверьте двустороннее сканирование. ") +
            "Центровка: " + std::to_string(centered) + "/" + std::to_string(images.size()) +
            ", QR: " + std::to_string(qr) + "/" + std::to_string(images.size()) +
            ", штрихкод: " + std::to_string(barcodes) + "/" + std::to_string(images.size()) + ". " +
            (handwritten > 0 ? "Вписанный номер следующего бланка распознан." : "Вписанный номер следующего бланка не подтверждён.");
        return {{"pdf",pdf.string()},{"success",success},{"message",message}};
    } catch (const std::exception& error) {
        return {{"pdf",pdf.string()},{"success",false},{"message",std::string("Не удалось завершить распознавание: ")+error.what()}};
    }
}

}
