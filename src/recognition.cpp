#include "station.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <future>
#include <numeric>
#include <sstream>
#include <opencv2/imgproc.hpp>

namespace de {
static double quantile(cv::Mat image, double fraction) {
    cv::Mat continuous = image.isContinuous() ? image : image.clone();
    cv::Mat flat = continuous.reshape(1, 1);
    std::vector<float> values;
    if (flat.depth() == CV_8U) {
        for (int i = 0; i < flat.cols; ++i) values.push_back(flat.at<unsigned char>(0, i));
    } else for (int i = 0; i < flat.cols; ++i) values.push_back(flat.at<float>(0, i));
    if (values.empty()) return 0;
    const double position = fraction * static_cast<double>(values.size() - 1);
    const auto index = static_cast<size_t>(position);
    std::nth_element(values.begin(), values.begin() + static_cast<ptrdiff_t>(index), values.end());
    const double lower = values[index];
    if (index + 1 == values.size()) return lower;
    const auto upper = *std::min_element(values.begin() + static_cast<ptrdiff_t>(index + 1), values.end());
    return lower + (upper - lower) * (position - static_cast<double>(index));
}

static cv::Rect content(const cv::Mat& image) {
    cv::Mat mask = image > 25, labels, stats, centers;
    int count = cv::connectedComponentsWithStats(mask, labels, stats, centers, 8);
    int largest = 0;
    for (int i = 1; i < count; ++i) largest = std::max(largest, stats.at<int>(i, cv::CC_STAT_AREA));
    cv::Rect result;
    for (int i = 1; i < count; ++i) {
        if (stats.at<int>(i, cv::CC_STAT_AREA) < std::max(2.0, largest * 0.02)) continue;
        cv::Rect box(stats.at<int>(i, cv::CC_STAT_LEFT), stats.at<int>(i, cv::CC_STAT_TOP),
                     stats.at<int>(i, cv::CC_STAT_WIDTH), stats.at<int>(i, cv::CC_STAT_HEIGHT));
        result = result.empty() ? box : result | box;
    }
    return result;
}

cv::Mat prepare_symbol(const cv::Mat& input, int size, int box, bool universal) {
    auto gray = gray_image(input);
    cv::Mat border;
    cv::hconcat(std::vector<cv::Mat>{gray.row(0), gray.row(gray.rows - 1), gray.col(0).t(), gray.col(gray.cols - 1).t()}, border);
    const bool dark_paper = quantile(border, 0.5) < 128;
    if (universal) {
        cv::Mat paper = dark_paper ? 255 - gray : gray;
        std::vector<cv::Point> pixels;
        cv::findNonZero(paper <= 30, pixels);
        if (pixels.empty()) return {};
        auto rect = cv::boundingRect(pixels);
        rect = (rect + cv::Size(4, 4) - cv::Point(2, 2)) & cv::Rect({}, gray.size());
        auto crop = paper(rect);
        const int side = std::max(crop.cols, crop.rows), dy = side - crop.rows, dx = side - crop.cols;
        cv::Mat square, resized;
        cv::copyMakeBorder(crop, square, dy / 2, dy - dy / 2, dx / 2, dx - dx / 2, cv::BORDER_CONSTANT, cv::Scalar(255));
        cv::resize(square, resized, {size, size}, 0, 0, cv::INTER_LINEAR);
        return resized;
    }
    cv::Mat wob = dark_paper ? gray : 255 - gray;
    auto rect = content(wob);
    if (rect.empty()) return {};
    cv::Mat crop = wob(rect).clone();
    const double work_scale = std::max(1.0, 128.0 / std::max(crop.rows, crop.cols));
    if (work_scale > 1) cv::resize(crop, crop, {}, work_scale, work_scale, cv::INTER_CUBIC);
    cv::Mat mask = crop > 25;
    cv::copyMakeBorder(mask, mask, 1, 1, 1, 1, cv::BORDER_CONSTANT, cv::Scalar(0));
    cv::Mat distances;
    cv::distanceTransform(mask, distances, cv::DIST_L2, 5);
    std::vector<float> selected;
    for (int y = 0; y < mask.rows; ++y) for (int x = 0; x < mask.cols; ++x)
        if (mask.at<unsigned char>(y, x)) selected.push_back(distances.at<float>(y, x));
    double width = selected.empty() ? 0 : 2 * quantile(cv::Mat(selected), 0.85);
    const double target = 0.11 * std::max(crop.rows, crop.cols);
    const int radius = std::min(32, static_cast<int>(std::nearbyint(std::abs(target - width) / 2)));
    if (width > 0 && radius >= 1) {
        const auto kernel = cv::getStructuringElement(cv::MORPH_ELLIPSE, {2 * radius + 1, 2 * radius + 1});
        if (target > width) cv::dilate(crop, crop, kernel); else cv::erode(crop, crop, kernel);
    }
    rect = content(crop);
    if (rect.empty()) return {};
    crop = crop(rect).clone();
    const auto moments = cv::moments(crop);
    if (moments.m00 <= 0) return {};
    const double scale = static_cast<double>(box) / std::max(crop.rows, crop.cols);
    const double center = (size - 1) / 2.0;
    const double tx = std::clamp(center - scale * moments.m10 / moments.m00, 0.0, std::max(0.0, size - 1 - scale * (crop.cols - 1)));
    const double ty = std::clamp(center - scale * moments.m01 / moments.m00, 0.0, std::max(0.0, size - 1 - scale * (crop.rows - 1)));
    if (scale < 1) {
        const double sigma = 0.5 / scale;
        const int kernel = 2 * static_cast<int>(std::nearbyint(3 * sigma)) + 1;
        cv::GaussianBlur(crop, crop, {kernel, kernel}, sigma);
    }
    cv::Mat out, transform = (cv::Mat_<double>(2, 3) << scale, 0, tx, 0, scale, ty);
    cv::warpAffine(crop, out, transform, {size, size}, cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar(0));
    return out;
}

Probs combine(const Probs& specialist, const Probs& universal) {
    static const std::map<std::string, std::string> aliases{
        {"0", "0OО"}, {"a", "AА"}, {"b", "BВ"}, {"c", "CС"}, {"e", "EЕ"}, {"h", "HН"},
        {"k", "KК"}, {"m", "MМ"}, {"o", "OО0"}, {"p", "PР"}, {"t", "TТ"}, {"x", "XХ"}, {"y", "YУ"}
    };
    static const auto lower = letters("abcdefghijklmnopqrstuvwxyzβбвгджзийлмнпртфцчшщъыьэюяё");
    static const auto upper = letters("ABCDEFGHIJKLMNOPQRSTUVWXYZΒБВГДЖЗИЙЛМНПРТФЦЧШЩЪЫЬЭЮЯЁ");
    Probs projected;
    for (const auto& [label, probability] : universal) {
        std::vector<std::string> symbols;
        auto alias = aliases.find(label);
        if (alias != aliases.end()) symbols = letters(alias->second);
        else {
            auto it = std::find(lower.begin(), lower.end(), label);
            symbols.push_back(it == lower.end() ? label : upper[static_cast<size_t>(it - lower.begin())]);
        }
        std::vector<std::string> candidates;
        double mass = 0;
        for (const auto& symbol : symbols) if (specialist.contains(symbol)) { candidates.push_back(symbol); mass += specialist.at(symbol); }
        for (const auto& symbol : candidates)
            projected[symbol] += probability * (mass > 0 ? specialist.at(symbol) / mass : 1.0 / static_cast<double>(candidates.size()));
    }
    Probs result;
    for (const auto& [label, probability] : specialist) result[label] = 0.7 * projected[label] + 0.3 * probability;
    return result;
}

Recognition::Recognition(Path directory) : directory_(std::move(directory)) {}

Recognition::Model& Recognition::model(const std::string& name) {
    if (!models_.contains(name)) {
        const auto config = read_json(directory_ / (name + ".json"));
        Model entry;
        entry.labels = config.at("labels").get<std::vector<std::string>>();
        entry.size = config.at("size"); entry.box = config.at("box");
        entry.temperature = config.value("temperature", 1.0);
        entry.net = cv::dnn::readNetFromONNX((directory_ / (name + ".onnx")).string());
        entry.net.setPreferableBackend(cv::dnn::DNN_BACKEND_OPENCV);
        entry.net.setPreferableTarget(cv::dnn::DNN_TARGET_CPU);
        models_.emplace(name, std::move(entry));
    }
    return models_.at(name);
}

static std::vector<Probs> infer(cv::dnn::Net& net, const std::vector<std::string>& labels,
                               const std::vector<cv::Mat>& tiles, double temperature) {
    std::vector<Probs> output;
    for (size_t start = 0; start < tiles.size(); start += 128) {
        const size_t end = std::min(tiles.size(), start + 128);
        std::vector<cv::Mat> batch(tiles.begin() + static_cast<ptrdiff_t>(start), tiles.begin() + static_cast<ptrdiff_t>(end));
        auto blob = cv::dnn::blobFromImages(batch, 1 / 127.5, {}, cv::Scalar(127.5));
        net.setInput(blob);
        cv::Mat logits = net.forward();
        if (logits.total() != batch.size() * labels.size()) throw std::runtime_error("Неверное число классов модели");
        logits = logits.reshape(1, static_cast<int>(batch.size()));
        for (int row = 0; row < logits.rows; ++row) {
            double maximum;
            cv::minMaxLoc(logits.row(row), nullptr, &maximum);
            double total = 0;
            Probs probabilities;
            for (size_t c = 0; c < labels.size(); ++c) {
                const double value = std::exp((logits.at<float>(row, static_cast<int>(c)) - maximum) / temperature);
                probabilities[labels[c]] = value; total += value;
            }
            for (auto& [label, value] : probabilities) value /= total;
            output.push_back(std::move(probabilities));
        }
    }
    return output;
}

static cv::Mat clean_cell_threshold(const cv::Mat& gray, Cell& cell, cv::Rect printed, double contrast) {
    const double cell_area = printed.area(), width = printed.width, height = printed.height;
    const double paper = quantile(gray, 0.8);
    cv::Mat ink = gray < std::max(24.0, paper - contrast), labels, stats, centroids;
    int count = cv::connectedComponentsWithStats(ink, labels, stats, centroids, 8);
    std::vector<int> inside(static_cast<size_t>(count));
    for (int y = printed.y; y < printed.br().y; ++y) for (int x = printed.x; x < printed.br().x; ++x)
        ++inside[static_cast<size_t>(labels.at<int>(y,x))];
    std::vector<int> owned;
    int largest = 0;
    for (int i = 1; i < count; ++i) {
        const int area = stats.at<int>(i,cv::CC_STAT_AREA);
        if (area < std::max(6.0,cell_area * 0.0015)) continue;
        const double fraction = inside[static_cast<size_t>(i)] / static_cast<double>(area);
        const cv::Point center(static_cast<int>(centroids.at<double>(i,0)),static_cast<int>(centroids.at<double>(i,1)));
        if (fraction >= 0.3 || (printed.contains(center) && fraction >= 0.2)) {
            owned.push_back(i); largest = std::max(largest,area);
        }
    }
    cv::Mat cleaned(gray.size(), CV_8U, cv::Scalar(255));
    int area = 0;
    bool extent = false;
    for (int i : owned) {
        const int size = stats.at<int>(i, cv::CC_STAT_AREA);
        if (size < std::max(6.0, cell_area * 0.0015) || size < std::min(largest * 0.03, cell_area * 0.004)) continue;
        gray.copyTo(cleaned, labels == i);
        area += size;
        extent |= stats.at<int>(i, cv::CC_STAT_WIDTH) >= width * 0.15 || stats.at<int>(i, cv::CC_STAT_HEIGHT) >= height * 0.15;
    }
    cell.ink = area / cell_area;
    cell.filled = cell.ink >= 0.8;
    cell.empty = cell.filled || area < std::max(10.0, cell_area * 0.003) || !extent;
    return cleaned;
}

static cv::Mat clean_cell(const cv::Mat& gray, Cell& cell, cv::Rect printed) {
    auto cleaned = clean_cell_threshold(gray,cell,printed,60);
    if (!cell.empty || cell.filled) return cleaned;
    Cell weak;
    auto alternative = clean_cell_threshold(gray,weak,printed,18);
    if (weak.empty || weak.filled) return cleaned;
    double minimum = 0, maximum = 0;
    cv::minMaxLoc(alternative,&minimum,&maximum);
    if (maximum-minimum < 18) return cleaned;
    alternative.convertTo(alternative,CV_8U,255/(maximum-minimum),-255*minimum/(maximum-minimum));
    cell = weak; cell.disagreement = true;
    return alternative;
}

std::vector<Cell> Recognition::predict(const std::vector<cv::Mat>& images, const std::string& name, const std::string& allowed,
                                      const std::vector<cv::Rect>& owners) {
    if (!owners.empty() && owners.size() != images.size()) throw std::runtime_error("Неверное число рамок клеток");
    auto& specialist = model(name);
    auto& universal = model("universal");
    std::vector<Cell> cells(images.size());
    for (size_t start = 0; start < images.size(); start += 16) {
        const auto end = std::min(images.size(), start + 16);
        std::vector<cv::Mat> clean, primary_tiles, secondary_tiles;
        std::vector<size_t> indices;
        for (size_t i = start; i < end; ++i) {
            auto gray = gray_image(images[i]);
            const auto printed = owners.empty() ? cv::Rect({},gray.size()) : owners[i];
            if (printed.empty() || (printed & cv::Rect({},gray.size())) != printed) throw std::runtime_error("Неверная рамка клетки");
            auto cleaned = clean_cell(gray, cells[i], printed);
            if (cells[i].empty) continue;
            auto primary = prepare_symbol(cleaned, universal.size, universal.box, true);
            auto secondary = prepare_symbol(cleaned, specialist.size * 2, specialist.box * 2, false);
            if (primary.empty() || secondary.empty()) { cells[i].disagreement = true; continue; }
            cv::resize(secondary, secondary, {specialist.size, specialist.size}, 0, 0, cv::INTER_AREA);
            primary_tiles.push_back(primary); secondary_tiles.push_back(secondary); indices.push_back(i); clean.push_back(cleaned);
        }
        if (indices.empty()) continue;
        auto primary_future = std::async(std::launch::async, [&] { return infer(universal.net, universal.labels, primary_tiles, universal.temperature); });
        auto secondary_probs = infer(specialist.net, specialist.labels, secondary_tiles, specialist.temperature);
        auto primary_probs = primary_future.get();
        for (size_t k = 0; k < indices.size(); ++k) {
            auto& cell = cells[indices[k]];
            const auto merged = combine(secondary_probs[k], primary_probs[k]);
            Cell specialist_cell; specialist_cell.probs = secondary_probs[k];
            Cell universal_cell; universal_cell.probs = combine(Probs{}, primary_probs[k]);
            Probs zero_specialist = secondary_probs[k];
            for (auto& [label, value] : zero_specialist) value *= 1e-12;
            universal_cell.probs = combine(zero_specialist, primary_probs[k]);
            cell.probs = merged;
            cell.disagreement |= specialist_cell.value() != universal_cell.value();
            const bool hard = cell.disagreement || cell.probability(cell.value()) < 0.94;
            if (hard) {
                std::vector<cv::Mat> variants{clean[k]}, secondary_augmented, primary_augmented;
                cv::Mat stretched, clahe;
                const double lo = quantile(clean[k], 0.02), hi = quantile(clean[k], 0.98);
                if (hi > lo) clean[k].convertTo(stretched, CV_8U, 255 / (hi - lo), -lo * 255 / (hi - lo));
                else stretched = clean[k];
                cv::createCLAHE(2.5, {8, 8})->apply(clean[k], clahe);
                variants.push_back(stretched); variants.push_back(clahe);
                for (const auto& variant : variants) {
                    auto cached = prepare_symbol(variant, specialist.size * 2, specialist.box * 2, false);
                    if (cached.empty()) continue;
                    const std::vector<std::vector<double>> transforms{{0,1,0,0},{-6,1,0,0},{6,1,0,0},{0,.94,0,0},{0,1.06,0,0},{-3,1.03,-2,0},{3,1.03,2,0},{0,1,0,-3},{0,1,0,3}};
                    for (const auto& t : transforms) {
                        auto transform = cv::getRotationMatrix2D(cv::Point2f(static_cast<float>(cached.cols - 1) / 2, static_cast<float>(cached.rows - 1) / 2), t[0], t[1]);
                        transform.at<double>(0,2) += t[2]; transform.at<double>(1,2) += t[3];
                        cv::Mat warped, tile;
                        cv::warpAffine(cached, warped, transform, cached.size(), cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar(0));
                        cv::resize(warped, tile, {specialist.size, specialist.size}, 0, 0, cv::INTER_AREA);
                        secondary_augmented.push_back(tile);
                    }
                }
                for (double angle : {-3.0, 0.0, 3.0}) {
                    auto tile = primary_tiles[k];
                    auto transform = cv::getRotationMatrix2D(cv::Point2f(static_cast<float>(tile.cols - 1) / 2, static_cast<float>(tile.rows - 1) / 2), angle, 1);
                    cv::Mat warped;
                    cv::warpAffine(tile, warped, transform, tile.size(), cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar(255));
                    primary_augmented.push_back(warped);
                }
                auto future = std::async(std::launch::async, [&] { return infer(universal.net, universal.labels, primary_augmented, universal.temperature); });
                auto secondary = infer(specialist.net, specialist.labels, secondary_augmented, specialist.temperature);
                auto primary = future.get();
                auto average = [](const std::vector<Probs>& values) {
                    Probs out;
                    for (const auto& row : values) for (const auto& [symbol, value] : row) out[symbol] += value / static_cast<double>(values.size());
                    return out;
                };
                cell.probs = combine(average(secondary), average(primary));
            }
            if (!allowed.empty()) {
                const auto symbols = letters(allowed);
                for (auto& [symbol, probability] : cell.probs)
                    if (std::find(symbols.begin(), symbols.end(), symbol) == symbols.end()) probability = 0;
            }
        }
    }
    return cells;
}

static size_t protocol_row_count(const cv::Mat& image, const Geometry& geometry) {
    const auto& rows = geometry.data().at("prtcl").at("rows");
    if (rows.size() < 2) return rows.size();
    const double pitch = rows[1].at("participant_num")[0][1].get<double>()-rows[0].at("participant_num")[0][1].get<double>();
    const double removed = rows[0].at("removed")[0][0], attended = rows[0].at("attended")[0][0];
    const double step = attended-removed;
    if (pitch <= 0 || step <= 0) return rows.size();
    cv::Mat mask;
    cv::threshold(image,mask,0,255,cv::THRESH_BINARY_INV|cv::THRESH_OTSU);
    const int band = std::max(2,cvRound(geometry.data().at("cell_width").get<double>()*0.06));
    for (size_t row = 0; row < rows.size(); ++row) {
        const double center = rows[row].at("participant_num")[0][1];
        const int top = std::clamp(cvRound(center-pitch*0.35),0,mask.rows-1);
        const int bottom = std::clamp(cvRound(center+pitch*0.35),top+1,mask.rows);
        int vertical = 0;
        for (const double x : {removed-step/2,(removed+attended)/2,attended+step/2}) {
            const int left = std::clamp(cvRound(x)-band,0,mask.cols-1), right = std::clamp(cvRound(x)+band+1,left+1,mask.cols);
            int count = 0;
            for (int y = top; y < bottom; ++y) count += cv::countNonZero(mask(cv::Rect(left,y,right-left,1))) > 0;
            vertical += count >= (bottom-top)*0.6;
        }
        const int y1 = std::clamp(cvRound(center+pitch/2)-band,0,mask.rows-1);
        const int y2 = std::clamp(cvRound(center+pitch/2)+band+1,y1+1,mask.rows);
        const int x1 = std::clamp(cvRound(removed-step/2),0,mask.cols-1), x2 = std::clamp(cvRound(attended+step/2),x1+1,mask.cols);
        int horizontal = 0;
        for (int x = x1; x < x2; ++x) horizontal += cv::countNonZero(mask(cv::Rect(x,y1,1,y2-y1))) > 0;
        if (vertical >= 2 && horizontal >= (x2-x1)*0.6) continue;
        if (vertical < 2 && horizontal < (x2-x1)*0.3) return row;
        return rows.size();
    }
    return rows.size();
}

Json Recognition::page(const cv::Mat& image, const Geometry& geometry, const std::string& type) {
    if (image.size() != geometry.size()) throw std::runtime_error("Скан не приведён к геометрии");
    Json fields = Json::object();
    std::vector<cv::Mat> numeric_images, letter_images;
    std::vector<cv::Rect> numeric_owners, letter_owners;
    std::vector<std::pair<std::string, size_t>> numeric_targets, letter_targets;
    const auto gray = gray_image(image);
    const size_t protocol_rows = type == "prtcl" ? protocol_row_count(gray,geometry) : 0;
    std::function<void(const Json&, const std::string&)> walk = [&](const Json& value, const std::string& path) {
        if (path == "solution_area" || path.starts_with("answers") || path.starts_with("answer_corrections")) return;
        if (value.is_array() && !value.empty() && value[0].is_array() && value[0].size() == 2 && value[0][0].is_number()) {
            fields[path] = Json::array();
            for (const auto& center : value) {
                auto rect = geometry.cell_rect(type, path, center);
                const int dx = cvRound(rect.width * 0.45), dy = cvRound(rect.height * 0.45);
                const auto context = (rect + cv::Size(2*dx,2*dy) - cv::Point(dx,dy)) & cv::Rect({},gray.size());
                auto& images = path.starts_with("fio") ? letter_images : numeric_images;
                auto& owners = path.starts_with("fio") ? letter_owners : numeric_owners;
                auto& targets = path.starts_with("fio") ? letter_targets : numeric_targets;
                targets.emplace_back(path, fields[path].size());
                fields[path].push_back(nullptr);
                images.push_back(gray(context));
                owners.push_back(rect - context.tl());
            }
        } else if (value.is_object()) {
            for (auto it = value.begin(); it != value.end(); ++it) walk(it.value(), path.empty() ? it.key() : path + "." + it.key());
        } else if (value.is_array()) {
            const size_t count = type == "prtcl" && path == "rows" ? std::min(value.size(),protocol_rows) : value.size();
            for (size_t i = 0; i < count; ++i) walk(value[i], path + "." + std::to_string(i));
        }
    };
    if (geometry.data().contains(type)) walk(geometry.data().at(type), "");
    auto apply = [&](const auto& images, const auto& targets, const auto& owners, const std::string& model_name) {
        auto cells = predict(images, model_name, "", owners);
        for (size_t i = 0; i < cells.size(); ++i) fields[targets[i].first][targets[i].second] = cells[i].json();
    };
    apply(numeric_images, numeric_targets, numeric_owners, "num10");
    if (!letter_images.empty()) apply(letter_images, letter_targets, letter_owners, "cyr35");
    return fields;
}
}
