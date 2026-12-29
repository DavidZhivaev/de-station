#include "station.hpp"

#include <algorithm>
#include <cctype>
#include <iomanip>
#include <sstream>
#include <zbar.h>
#include <ZXing/ReadBarcode.h>
#include <opencv2/imgproc.hpp>
#include <opencv2/objdetect.hpp>

namespace de {
Json Identity::json() const {
    return {{"type", type}, {"code", code}, {"work", work}, {"source", source}, {"barcodes", barcodes}, {"conflict", conflict}};
}

Identity parse_qr(const std::string& text, const Geometry& geometry) {
    Identity result;
    if (text.size() != 64) return result;
    std::vector<unsigned char> bytes;
    for (size_t i = 0; i < text.size(); i += 2) {
        auto digit = [](unsigned char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        const int a = digit(text[i]), b = digit(text[i + 1]);
        if (a < 0 || b < 0) return result;
        bytes.push_back(static_cast<unsigned char>(a * 16 + b));
    }
    if (bytes[0] != 1) return result;
    if (bytes[30] != 0 || bytes[31] != 0) return result;
    const std::string type(bytes.begin() + 1, bytes.begin() + 6);
    if (!geometry.known(type)) return result;
    uint64_t id = 0;
    for (int i = 6; i < 14; ++i) id = (id << 8) | bytes[i];
    const auto code = std::to_string(id);
    if (!decimal(code, 13)) return result;
    std::ostringstream work;
    for (int i = 14; i < 30; ++i) {
        if (i == 18 || i == 20 || i == 22 || i == 24) work << '-';
        work << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(bytes[i]);
    }
    if (work.str() == "00000000-0000-0000-0000-000000000000") return result;
    result.type = type; result.code = code; result.work = work.str(); result.source = "qr";
    return result;
}

static void accept_code(const std::string& text, bool qr, const Geometry& geometry, Identity& result) {
    if (qr) {
        auto found = parse_qr(text, geometry);
        if (!found.valid()) return;
        if (!result.type.empty() && (found.type != result.type || found.code != result.code || found.work != result.work)) result.conflict = true;
        else {
            result.type = found.type; result.code = found.code;
            result.work = found.work; result.source = found.source;
        }
    } else if (decimal(text, 13) && std::find(result.barcodes.begin(), result.barcodes.end(), text) == result.barcodes.end())
        result.barcodes.push_back(text);
}

static void read_codes(const cv::Mat& gray, const Geometry& geometry, Identity& result, bool harder,
                       ZXing::Binarizer binarizer = ZXing::Binarizer::LocalAverage) {
    ZXing::ReaderOptions hints;
    hints.setFormats(ZXing::BarcodeFormat::QRCode | ZXing::BarcodeFormat::Code128 |
                     ZXing::BarcodeFormat::EAN13 | ZXing::BarcodeFormat::ITF | ZXing::BarcodeFormat::Code39);
    hints.setTryHarder(harder).setTryRotate(true).setTryDownscale(true);
    hints.setBinarizer(binarizer).setTryInvert(harder);
    ZXing::ImageView view(gray.data, gray.cols, gray.rows, ZXing::ImageFormat::Lum, static_cast<int>(gray.step));
    for (const auto& decoded : ZXing::ReadBarcodes(view, hints)) {
        if (!decoded.isValid()) continue;
        accept_code(decoded.text(),decoded.format() == ZXing::BarcodeFormat::QRCode,geometry,result);
    }
}

Identity quick_codes(const cv::Mat& image, const Geometry& geometry) {
    Identity result;
    read_codes(gray_image(image),geometry,result,false);
    if (result.barcodes.size() > 1) result.conflict = true;
    if (!result.type.empty() && !result.barcodes.empty() && result.code != result.barcodes.front()) result.conflict = true;
    if (result.code.empty() && result.barcodes.size() == 1) result.code = result.barcodes.front();
    return result;
}

static void zbar_codes(const cv::Mat& gray, const Geometry& geometry, Identity& result) {
    const auto pixels = gray.isContinuous() ? gray : gray.clone();
    std::unique_ptr<zbar::zbar_image_scanner_t,decltype(&zbar::zbar_image_scanner_destroy)> scanner(zbar::zbar_image_scanner_create(),zbar::zbar_image_scanner_destroy);
    std::unique_ptr<zbar::zbar_image_t,decltype(&zbar::zbar_image_destroy)> image(zbar::zbar_image_create(),zbar::zbar_image_destroy);
    if (!scanner || !image) throw std::runtime_error("Не удалось запустить резервный декодер");
    zbar::zbar_image_scanner_set_config(scanner.get(),zbar::ZBAR_NONE,zbar::ZBAR_CFG_ENABLE,0);
    for (auto format : {zbar::ZBAR_QRCODE,zbar::ZBAR_EAN13,zbar::ZBAR_CODE128})
        zbar::zbar_image_scanner_set_config(scanner.get(),format,zbar::ZBAR_CFG_ENABLE,1);
    zbar::zbar_image_set_format(image.get(),zbar_fourcc('Y','8','0','0'));
    zbar::zbar_image_set_size(image.get(),static_cast<unsigned>(pixels.cols),static_cast<unsigned>(pixels.rows));
    zbar::zbar_image_set_data(image.get(),pixels.data,static_cast<unsigned long>(pixels.total()),nullptr);
    if (zbar::zbar_scan_image(scanner.get(),image.get()) < 0) return;
    for (auto symbol = zbar::zbar_image_first_symbol(image.get()); symbol; symbol = zbar::zbar_symbol_next(symbol)) {
        const auto type = zbar::zbar_symbol_get_type(symbol);
        const std::string text(zbar::zbar_symbol_get_data(symbol),zbar::zbar_symbol_get_data_length(symbol));
        accept_code(text,type == zbar::ZBAR_QRCODE,geometry,result);
    }
}

static void rectified_qr(const cv::Mat& gray, const Geometry& geometry, Identity& identity) {
    const double scale = std::min(1.0, 1800.0 / std::max(gray.cols, gray.rows));
    cv::Mat small;
    cv::resize(gray, small, {}, scale, scale, cv::INTER_AREA);
    cv::QRCodeDetector detector;
    std::vector<cv::Point2f> points;
    if (!detector.detectMulti(small, points) || points.size() % 4) return;
    for (size_t start = 0; start < points.size(); start += 4) {
        std::vector<cv::Point2f> source;
        for (size_t i = 0; i < 4; ++i) source.push_back(points[start + i] * static_cast<float>(1 / scale));
        const std::vector<cv::Point2f> target{{32,32},{543,32},{543,543},{32,543}};
        auto matrix = cv::getPerspectiveTransform(source, target);
        cv::Mat flat;
        cv::warpPerspective(gray, flat, matrix, {576,576}, cv::INTER_CUBIC, cv::BORDER_CONSTANT, cv::Scalar(255));
        read_codes(flat, geometry, identity, true);
        if (identity.valid()) return;
        read_codes(binarize(flat), geometry, identity, true, ZXing::Binarizer::FixedThreshold);
        if (identity.valid()) return;
        cv::medianBlur(flat,flat,3);
        cv::Ptr<cv::CLAHE> clahe = cv::createCLAHE(3.0,{6,6});
        clahe->apply(flat,flat);
        zbar_codes(flat,geometry,identity);
        if (identity.valid()) return;
        cv::adaptiveThreshold(flat,flat,255,cv::ADAPTIVE_THRESH_GAUSSIAN_C,cv::THRESH_BINARY,55,4);
        read_codes(flat,geometry,identity,true,ZXing::Binarizer::FixedThreshold);
        if (identity.valid()) return;
    }
}

Identity decode_codes(const cv::Mat& original, const Alignment& aligned, const Geometry& geometry) {
    Identity result;
    std::vector<cv::Mat> regions;
    const auto original_gray = gray_image(original);
    regions.push_back(original_gray);
    if (aligned.valid()) {
        auto gray = gray_image(aligned.full_image.empty() ? aligned.image : aligned.full_image);
        regions.insert(regions.begin(),gray(cv::Rect(0,0,gray.cols,std::max(1,gray.rows/3))));
    }
    for (const auto& region : regions) {
        read_codes(region, geometry, result, false);
        if (result.valid() && !result.barcodes.empty()) break;
    }
    if (result.type.empty() || result.barcodes.empty()) {
        const auto complete = [&] { return result.valid() && !result.barcodes.empty(); };
        for (const auto& region : regions) {
            if (!aligned.valid() && region.total() > 25000000) continue;
            read_codes(region, geometry, result, true);
            if (complete()) break;
            cv::Mat contrast;
            cv::createCLAHE(2.0, {8, 8})->apply(region, contrast);
            read_codes(contrast, geometry, result, true);
            if (complete()) break;
            cv::Mat binary = binarize(region);
            read_codes(binary, geometry, result, true);
            if (complete()) break;
            if (region.rows <= 1000) {
                cv::Mat enlarged;
                cv::resize(region, enlarged, {}, 2, 2, cv::INTER_CUBIC);
                read_codes(enlarged, geometry, result, true);
                if (complete()) break;
            }
            cv::Mat inverted = 255 - region;
            read_codes(inverted, geometry, result, true);
            if (complete()) break;
            cv::Mat otsu;
            cv::threshold(region, otsu, 0, 255, cv::THRESH_BINARY | cv::THRESH_OTSU);
            read_codes(otsu, geometry, result, true, ZXing::Binarizer::FixedThreshold);
            if (complete()) break;
            cv::Mat blurred, sharp;
            cv::GaussianBlur(region, blurred, {0,0}, 1.1);
            cv::addWeighted(region, 1.8, blurred, -0.8, 0, sharp);
            read_codes(sharp, geometry, result, true, ZXing::Binarizer::GlobalHistogram);
            if (complete()) break;
            rectified_qr(region, geometry, result);
            if (complete()) break;
        }
    }
    if (result.type.empty() || result.barcodes.empty()) for (const auto& region : regions) {
        zbar_codes(region,geometry,result);
        if (result.valid() && !result.barcodes.empty()) break;
        zbar_codes(binarize(region),geometry,result);
        if (result.valid() && !result.barcodes.empty()) break;
    }
    if (result.type.empty()) {
        const int side = std::min(std::max(original_gray.cols/2,600),original_gray.rows);
        const int step = std::max(1,side*3/4);
        bool found = false;
        for (int y = 0; y < original_gray.rows && !found; y += step) for (int x = 0; x < original_gray.cols && !found; x += step) {
            const auto rect = cv::Rect(x,y,std::min(side,original_gray.cols-x),std::min(side,original_gray.rows-y));
            if (rect.width < 100 || rect.height < 100) continue;
            cv::Mat tile;
            cv::copyMakeBorder(original_gray(rect),tile,24,24,24,24,cv::BORDER_CONSTANT,cv::Scalar(255));
            read_codes(tile,geometry,result,true);
            if (result.valid()) { found = true; break; }
            rectified_qr(tile,geometry,result);
            if (result.valid()) { found = true; break; }
            zbar_codes(tile,geometry,result);
            if (result.valid()) found = true;
        }
    }
    if (result.barcodes.size() > 1) result.conflict = true;
    if (!result.type.empty() && !result.barcodes.empty() && result.code != result.barcodes.front()) result.conflict = true;
    if (result.code.empty() && result.barcodes.size() == 1) result.code = result.barcodes.front();
    return result;
}

void recover_identity(Identity& identity, const Json& state, const std::string& work,
                      const std::set<std::string>& observed_types) {
    if (identity.conflict || identity.code.empty()) return;
    const std::string state_work = state.value("work_id", work);
    if (!work.empty() && !state_work.empty() && work != state_work) { identity.conflict = true; return; }
    if (!work.empty() && !identity.work.empty() && work != identity.work) { identity.conflict = true; return; }
    if (!state_work.empty() && !identity.work.empty() && state_work != identity.work) { identity.conflict = true; return; }
    if (!state.contains("sheet_types")) return;
    if (!state.at("sheet_types").contains(identity.code)) { identity.conflict = true; return; }
    const auto& types = state.at("sheet_types").at(identity.code);
    std::set<std::string> available;
    for (auto it = types.begin(); it != types.end(); ++it) available.insert(it.value().get<std::string>());
    if (!identity.type.empty()) {
        if (!available.contains(identity.type)) identity.conflict = true;
        return;
    }
    for (const auto& observed : observed_types) available.erase(observed);
    if (available.size() != 1 || state_work.empty()) return;
    identity.type = *available.begin();
    identity.work = state_work;
    identity.source = "barcode+backend+complement";
}
}
