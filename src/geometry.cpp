#include "station.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <sstream>
#include <opencv2/calib3d.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/video/tracking.hpp>

namespace de {
Geometry::Geometry(const Path& path) : data_(read_json(path)) {
    if (!data_.contains("page") || !data_.contains("markers") || data_.value("ref_width", 0) <= 0 || data_.value("ref_height", 0) <= 0)
        throw std::runtime_error("Неверная геометрия генератора");
}

bool Geometry::known(const std::string& type) const { return data_.at("markers").contains(type); }
bool Geometry::title(const std::string& type) const { return type.starts_with("tit") || type.starts_with("t3"); }
cv::Size Geometry::size() const { return {data_.at("ref_width"), data_.at("ref_height")}; }

std::vector<std::string> Geometry::types() const {
    std::vector<std::string> out;
    for (auto it = data_.at("markers").begin(); it != data_.at("markers").end(); ++it) out.push_back(it.key());
    std::sort(out.begin(), out.end(), [this](const auto& a, const auto& b) {
        const auto n = markers(a).size(), m = markers(b).size();
        return n == m ? a < b : n < m;
    });
    return out;
}

std::vector<cv::Point2f> Geometry::markers(const std::string& type) const {
    std::vector<cv::Point2f> points;
    const auto& page = data_.at("page");
    const double height = page.at("height_pt"), dpi = page.at("dpi");
    const double origin_x = page.at("crop_pt")[0], origin_y = page.at("crop_pt")[1];
    for (const auto& rect : data_.at("markers").at(type)) {
        const double x = rect[0].get<double>() + rect[2].get<double>() / 2;
        const double y = height - rect[1].get<double>() - rect[3].get<double>() / 2;
        points.emplace_back(static_cast<float>((x - origin_x) * dpi / 72), static_cast<float>((y - origin_y) * dpi / 72));
    }
    return points;
}

cv::Rect Geometry::cell_rect(const std::string& type, const std::string& field, const Json& center) const {
    std::string key = type;
    std::string token;
    std::istringstream parts(field);
    while (std::getline(parts, token, '.'))
        if (token.find_first_not_of("0123456789") != std::string::npos) key += "." + token;
    const auto& sizes = data_.at("cell_sizes");
    double width = data_.at("cell_width"), height = data_.at("cell_height");
    if (sizes.contains(key)) { width = sizes[key][0]; height = sizes[key][1]; }
    const double fraction = data_.value("cell_margin_fraction", 0.06);
    width /= 1 + 2 * fraction;
    height /= 1 + 2 * fraction;
    const double x = center[0], y = center[1];
    const int w = std::max(1, static_cast<int>(std::round(width)));
    const int h = std::max(1, static_cast<int>(std::round(height)));
    cv::Rect rect(static_cast<int>(std::round(x - w / 2.0)), static_cast<int>(std::round(y - h / 2.0)), w, h);
    if ((rect & cv::Rect({}, size())) != rect) throw std::runtime_error("Клетка за пределами геометрии: " + key);
    return rect;
}

void suppress_grid(cv::Mat& gray, const Geometry& geometry, const std::string& type) {
    if (gray.type() != CV_8UC1 || gray.size() != geometry.size() || type == "prtcl") return;
    const auto& layout = geometry.data().at(type);
    const Json* area = layout.contains("solution_area") ? &layout.at("solution_area") :
        (type == "blan1" || type == "blan2") ? &geometry.data().at("solution_area") : nullptr;
    cv::Mat borders(gray.size(),CV_8U,cv::Scalar(0));
    std::function<void(const Json&,std::string)> mark = [&](const Json& value,const std::string& path) {
        if (path == "solution_area") return;
        if (value.is_array() && !value.empty() && value[0].is_array() && value[0].size() == 2 && value[0][0].is_number()) {
            for (const auto& center : value) cv::rectangle(borders,geometry.cell_rect(type,path,center),cv::Scalar(255),5);
        } else if (value.is_object() || value.is_array()) {
            for (const auto& [key,child] : value.items()) mark(child,path.empty() ? key : path+"."+key);
        }
    };
    mark(layout,"");
    cv::Mat ink, dots(gray.size(),CV_8U,cv::Scalar(0));
    cv::threshold(gray,ink,224,255,cv::THRESH_BINARY_INV);
    if (cv::countNonZero(ink) > gray.rows*gray.cols/3) return;
    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(ink,contours,cv::RETR_LIST,cv::CHAIN_APPROX_SIMPLE);
    std::vector<cv::Rect> boxes;
    cv::Mat protect;
    cv::threshold(gray,protect,237,255,cv::THRESH_BINARY_INV);
    for (const auto& contour : contours) {
        const auto box = cv::boundingRect(contour);
        if (box.width > 3 || box.height > 3 || box.x < 40 || box.y < 40 ||
            box.br().x+40 >= gray.cols || box.br().y+40 >= gray.rows) continue;
        const cv::Rect around(box.x-1,box.y-1,box.width+2,box.height+2);
        if (cv::countNonZero(ink(around)) != cv::countNonZero(ink(box))) continue;
        double low;
        cv::minMaxLoc(gray(box),&low);
        if (low < 90 || low > 220) continue;
        dots.at<uchar>(box.y+box.height/2,box.x+box.width/2) = static_cast<uchar>(low);
        boxes.push_back(box);
        protect(box).setTo(0,ink(box));
    }
    cv::dilate(protect,protect,cv::getStructuringElement(cv::MORPH_RECT,{17,17}));
    for (const auto& box : boxes) {
        if (cv::countNonZero(protect(box))) continue;
        const int x = box.x+box.width/2, y = box.y+box.height/2;
        const bool cell = borders.at<uchar>(y,x) != 0;
        if (!cell && (!area || x < (*area)[0].get<int>() || y < (*area)[1].get<int>() ||
            x > (*area)[2].get<int>() || y > (*area)[3].get<int>())) continue;
        const int tone = dots.at<uchar>(y,x);
        for (int axis : {0,1}) {
            int hits = 0;
            for (int k : {-3,-2,-1,1,2,3}) {
                const int offset = cvRound(k*(cell ? 2.8 : 1.2)*300/72);
                bool hit = false;
                for (int j = -1; j <= 1; ++j) for (int i = -1; i <= 1; ++i) {
                    const int other = dots.at<uchar>(y+j+axis*offset,x+i+(1-axis)*offset);
                    if (std::abs(tone-other) <= 24) hit = true;
                }
                hits += hit;
            }
            if (hits >= (cell ? 4 : 5)) {
                if (!cell) {
                    int parallels = 0;
                    for (int line : {-2,-1,1,2}) {
                        const int delta = cvRound(line*14.56*300/72);
                        const int px = x+axis*delta, py = y+(1-axis)*delta;
                        if (px < 8 || py < 8 || px >= gray.cols-8 || py >= gray.rows-8) continue;
                        int matches = 0;
                        for (int k : {-5,0,5}) {
                            bool match = false;
                            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx)
                                if (std::abs(tone-dots.at<uchar>(py+dy+axis*k,px+dx+(1-axis)*k)) <= 24) match = true;
                            matches += match;
                        }
                        parallels += matches >= 2;
                    }
                    if (parallels < 2) continue;
                }
                gray(box).setTo(255,ink(box));
                break;
            }
        }
    }
}

Json Alignment::json() const {
    return {{"valid", valid()}, {"layout", layout}, {"matched", matched}, {"expected", expected}, {"residual", residual}};
}

static std::vector<cv::Point2f> square_centers(const cv::Mat& mask, double scale) {
    std::vector<std::vector<cv::Point>> contours;
    cv::findContours(mask, contours, cv::RETR_LIST, cv::CHAIN_APPROX_SIMPLE);
    std::vector<cv::Point2f> result;
    const double side = 14 * scale;
    for (const auto& contour : contours) {
        const auto rect = cv::boundingRect(contour);
        if (rect.width < side * 0.45 || rect.height < side * 0.45 || rect.width > side * 1.9 || rect.height > side * 1.9) continue;
        if (std::abs(std::log(static_cast<double>(rect.width) / rect.height)) > 0.35) continue;
        if (cv::contourArea(contour) / rect.area() < 0.72) continue;
        if (cv::countNonZero(mask(rect)) / static_cast<double>(rect.area()) < 0.75) continue;
        const auto moments = cv::moments(contour);
        if (moments.m00 <= 0) continue;
        const cv::Point2f point(static_cast<float>(moments.m10 / moments.m00), static_cast<float>(moments.m01 / moments.m00));
        bool duplicate = false;
        for (const auto& existing : result) if (cv::norm(existing - point) < side * 0.3) duplicate = true;
        if (!duplicate) result.push_back(point);
    }
    if (result.size() > 200) return {};
    return result;
}

static int nearest(const std::vector<cv::Point2f>& points, cv::Point2f target, double tolerance,
                   const std::set<int>& used = {}) {
    int best = -1;
    for (size_t i = 0; i < points.size(); ++i) {
        if (used.contains(static_cast<int>(i))) continue;
        const double distance = cv::norm(points[i] - target);
        if (distance < tolerance) { best = static_cast<int>(i); tolerance = distance; }
    }
    return best;
}

static bool better(const Alignment& a, const Alignment& b) {
    return b.matrix.empty() || a.matched > b.matched || (a.matched == b.matched && a.residual + 0.05 < b.residual);
}

static Alignment fit_squares(const std::vector<cv::Point2f>& points, double scale,
                             const Geometry& geometry, const std::string& type) {
    Alignment best;
    if (points.size() < 5) return best;
    const auto baseline = geometry.markers("blan1");
    const double baseline_span = cv::norm(baseline[3] - baseline[2]);
    const double expected_span = baseline_span * scale / (300.0 / 72);
    const double ratio_up = (baseline[2].y - baseline[0].y) / baseline_span;
    const double ratio_left = (baseline[0].x - baseline[2].x) / baseline_span;
    int attempts = 0;
    for (size_t i = 0; i < points.size(); ++i) for (size_t j = 0; j < points.size(); ++j) {
        auto direction = points[j] - points[i];
        const double distance = cv::norm(direction);
        if (direction.x < 0 || std::abs(direction.y) > direction.x * 0.3) continue;
        for (int span_steps : {3, 2}) {
            const double span = distance * 3 / span_steps;
            if (std::abs(span - expected_span) > expected_span * 0.2) continue;
            const auto unit = direction * static_cast<float>(1 / distance);
            const cv::Point2f up(unit.y, -unit.x);
            for (int start = 0; start + span_steps <= 3; ++start) {
                const auto left = points[i] - unit * static_cast<float>(span * start / 3);
                const auto right = left + unit * static_cast<float>(span);
                const double tolerance = 14 * scale * 0.65;
                int bottom_matches = 0;
                for (int k = 0; k < 4; ++k)
                    if (nearest(points, left + unit * static_cast<float>(span * k / 3), tolerance) >= 0) ++bottom_matches;
                if (bottom_matches < 3) continue;
                if (++attempts > 120) return best;
                const auto top_left = left + up * static_cast<float>(span * ratio_up) + unit * static_cast<float>(span * ratio_left);
                const auto top_right = right + up * static_cast<float>(span * ratio_up);
                const int tl = nearest(points, top_left, 14 * scale * 2.5);
                int tr = nearest(points, top_right, 14 * scale);
                if (tr >= 0 && std::abs((points[tr] - top_right).dot(unit)) > 14 * scale * 0.5) tr = -1;
                if (tl < 0 && tr < 0) continue;
                std::vector<cv::Point2f> source, destination;
                for (int k = 0; k < 4; ++k) {
                    const int hit = nearest(points, left + unit * static_cast<float>(span * k / 3), tolerance);
                    if (hit < 0) continue;
                    source.push_back(points[hit]);
                    destination.push_back(baseline[2] + (baseline[3] - baseline[2]) * (static_cast<float>(k) / 3));
                }
                if (tl >= 0) { source.push_back(points[tl]); destination.push_back(baseline[0]); }
                if (tr >= 0) { source.push_back(points[tr]); destination.push_back(baseline[1]); }
                cv::Mat bootstrap;
                if (tl >= 0 && tr >= 0 && nearest(points, left, tolerance) >= 0 && nearest(points, right, tolerance) >= 0) {
                    std::vector<cv::Point2f> corners{points[tl], points[tr], points[nearest(points, left, tolerance)], points[nearest(points, right, tolerance)]};
                    bootstrap = cv::getPerspectiveTransform(corners, std::vector<cv::Point2f>{baseline[0], baseline[1], baseline[2], baseline[3]});
                } else {
                    std::vector<cv::Point2f> src{left, right, tl >= 0 ? points[tl] : points[tr]};
                    std::vector<cv::Point2f> dst{baseline[2], baseline[3], tl >= 0 ? baseline[0] : baseline[1]};
                    auto affine = cv::getAffineTransform(src, dst);
                    bootstrap = cv::Mat::eye(3, 3, CV_64F);
                    affine.copyTo(bootstrap(cv::Rect(0, 0, 3, 2)));
                }
                if (std::abs(cv::determinant(bootstrap)) < 1e-9) continue;
                const auto layouts = type.empty() ? geometry.types() : std::vector<std::string>{type};
                for (const auto& layout : layouts) {
                    const auto expected = geometry.markers(layout);
                    std::vector<cv::Point2f> guesses;
                    cv::perspectiveTransform(expected, guesses, bootstrap.inv());
                    source.clear(); destination.clear();
                    std::set<int> used;
                    for (size_t k = 0; k < expected.size(); ++k) {
                        const int hit = nearest(points, guesses[k], 14 * scale * 0.8, used);
                        if (hit < 0) continue;
                        used.insert(hit);
                        source.push_back(points[hit]); destination.push_back(expected[k]);
                    }
                    if (source.size() < 5) continue;
                    cv::Mat inliers;
                    const auto upper = std::count_if(destination.begin(),destination.end(),[&](const auto& point) { return point.y < static_cast<float>(geometry.size().height) / 2; });
                    cv::Mat matrix;
                    if (upper < 2 || destination.size() - static_cast<size_t>(upper) < 2) {
                        matrix = bootstrap.clone();
                        inliers = cv::Mat::ones(static_cast<int>(source.size()),1,CV_8U);
                    } else matrix = cv::findHomography(source, destination, cv::RANSAC, 8, inliers, 600, 0.995);
                    if (matrix.empty() || cv::countNonZero(inliers) < 5) continue;
                    std::vector<cv::Point2f> projected;
                    cv::perspectiveTransform(source, projected, matrix);
                    double residual = 0;
                    int count = 0;
                    double min_y = 1e9, max_y = -1e9;
                    for (size_t k = 0; k < projected.size(); ++k) if (inliers.at<unsigned char>(static_cast<int>(k))) {
                        residual += cv::norm(projected[k] - destination[k]); ++count;
                        min_y = std::min(min_y, static_cast<double>(destination[k].y));
                        max_y = std::max(max_y, static_cast<double>(destination[k].y));
                    }
                    if (max_y - min_y < geometry.size().height * 0.8) continue;
                    residual /= count;
                    if (residual > 6) continue;
                    Alignment fit;
                    fit.matrix = matrix; fit.layout = layout; fit.matched = count;
                    fit.expected = static_cast<int>(expected.size()); fit.residual = residual;
                    if (better(fit, best)) best = fit;
                }
            }
        }
    }
    return best;
}

Alignment align_page(const cv::Mat& image, const Geometry& geometry, const std::string& type, bool include_full) {
    if (!type.empty() && !geometry.known(type)) throw std::runtime_error("Неизвестный тип бланка");
    auto gray = gray_image(image);
    if (gray.rows < 400 || gray.cols < 300 || gray.total() > 120000000) return {};
    Alignment best;
    for (int angle = 0; angle < 4; ++angle) {
        if ((gray.cols > gray.rows) != (angle % 2 == 1)) continue;
        cv::Mat rotated;
        cv::Mat rotation = cv::Mat::eye(3, 3, CV_64F);
        if (angle == 0) rotated = gray;
        if (angle == 1) {
            cv::rotate(gray, rotated, cv::ROTATE_90_CLOCKWISE);
            rotation = (cv::Mat_<double>(3, 3) << 0, -1, gray.rows - 1, 1, 0, 0, 0, 0, 1);
        }
        if (angle == 2) {
            cv::rotate(gray, rotated, cv::ROTATE_180);
            rotation = (cv::Mat_<double>(3, 3) << -1, 0, gray.cols - 1, 0, -1, gray.rows - 1, 0, 0, 1);
        }
        if (angle == 3) {
            cv::rotate(gray, rotated, cv::ROTATE_90_COUNTERCLOCKWISE);
            rotation = (cv::Mat_<double>(3, 3) << 0, 1, 0, -1, 0, gray.cols - 1, 0, 0, 1);
        }
        const double shrink = std::min(1.0, 1800.0 / rotated.rows);
        cv::Mat small;
        cv::resize(rotated, small, {}, shrink, shrink, cv::INTER_AREA);
        const double scale = small.rows / geometry.data().at("page").at("height_pt").get<double>();
        cv::Mat mask;
        cv::threshold(small, mask, 0, 255, cv::THRESH_BINARY_INV | cv::THRESH_OTSU);
        for (int pass = 0; pass < 4; ++pass) {
            if (pass == 3) {
                if (!best.matrix.empty()) break;
                cv::Mat enhanced;
                cv::createCLAHE(3.0,{12,12})->apply(small,enhanced);
                cv::GaussianBlur(enhanced,enhanced,{5,5},1.2);
                cv::adaptiveThreshold(enhanced,mask,255,cv::ADAPTIVE_THRESH_MEAN_C,cv::THRESH_BINARY_INV,91,5);
            }
            if (pass == 1) {
                int side = std::max(3, static_cast<int>(14 * scale / 3) | 1);
                cv::morphologyEx(mask, mask, cv::MORPH_OPEN, cv::getStructuringElement(cv::MORPH_RECT, {side, side}));
            }
            if (pass == 2) cv::adaptiveThreshold(small, mask, 255, cv::ADAPTIVE_THRESH_GAUSSIAN_C, cv::THRESH_BINARY_INV, 61, 9);
            auto fit = fit_squares(square_centers(mask, scale), scale, geometry, type);
            if (fit.matrix.empty()) continue;
            fit.matrix = fit.matrix * (cv::Mat_<double>(3, 3) << shrink, 0, 0, 0, shrink, 0, 0, 0, 1) * rotation;
            if (better(fit, best)) best = fit;
            if (fit.matched == fit.expected && fit.residual < 1.5) break;
        }
    }
    if (!best.matrix.empty()) {
        cv::warpPerspective(image, best.image, best.matrix, geometry.size(), cv::INTER_CUBIC, cv::BORDER_CONSTANT, cv::Scalar::all(255));
        if (!include_full) return best;
        const auto& page = geometry.data().at("page");
        const double scale = page.at("dpi").get<double>()/72;
        double padding_pt = 0;
        for (const auto& marker : geometry.data().at("markers").at(best.layout)) padding_pt = std::max(padding_pt,marker[2].get<double>());
        const int padding = static_cast<int>(std::ceil(padding_pt*scale));
        const int width = static_cast<int>(std::ceil(page.at("width_pt").get<double>()*scale))+2*padding;
        const int height = static_cast<int>(std::ceil(page.at("height_pt").get<double>()*scale))+2*padding;
        cv::Mat translate = (cv::Mat_<double>(3,3) << 1,0,page.at("crop_pt")[0].get<double>()*scale+padding,
                             0,1,page.at("crop_pt")[1].get<double>()*scale+padding,0,0,1);
        cv::warpPerspective(image,best.full_image,translate*best.matrix,{width,height},cv::INTER_CUBIC,cv::BORDER_CONSTANT,cv::Scalar::all(255));
    }
    return best;
}

cv::Mat binarize(const cv::Mat& image) {
    auto gray = gray_image(image);
    cv::Mat floating, mean, squares, variance, deviation, threshold, binary;
    gray.convertTo(floating, CV_32F);
    cv::boxFilter(floating, mean, CV_32F, {41, 41});
    cv::boxFilter(floating.mul(floating), squares, CV_32F, {41, 41});
    cv::max(squares - mean.mul(mean), 0, variance);
    cv::sqrt(variance, deviation);
    threshold = mean.mul(1 + 0.2 * (deviation / 128 - 1));
    cv::compare(floating, threshold, binary, cv::CMP_GT);
    return binary;
}

cv::Mat annotation_difference(const cv::Mat& first, const cv::Mat& second, cv::Rect area) {
    if (first.size() != second.size()) throw std::runtime_error("Размеры проходов не совпадают");
    area &= cv::Rect({}, first.size());
    if (area.empty()) throw std::runtime_error("Нет поля решений");
    cv::Mat before = gray_image(first), after = gray_image(second), warp = cv::Mat::eye(2, 3, CV_32F);
    if (cv::norm(before(area),after(area),cv::NORM_INF) == 0) return cv::Mat(first.size(),CV_8UC4,cv::Scalar::all(0));
    cv::Mat before_f, after_f;
    before(area).convertTo(before_f, CV_32F, 1.0 / 255);
    after(area).convertTo(after_f, CV_32F, 1.0 / 255);
    double correlation = -1;
    try {
        correlation = cv::findTransformECC(before_f, after_f, warp, cv::MOTION_EUCLIDEAN,
            cv::TermCriteria(cv::TermCriteria::COUNT | cv::TermCriteria::EPS, 40, 1e-5));
    } catch (const cv::Exception&) {}
    if (correlation < 0.7 || std::abs(warp.at<float>(0,2)) > 12 || std::abs(warp.at<float>(1,2)) > 12) {
        cv::Mat stable(first.size(),CV_8U,cv::Scalar::all(255));
        const auto excluded = (area + cv::Size(32,32) - cv::Point(16,16)) & cv::Rect({},first.size());
        stable(excluded).setTo(0);
        const double scale = std::min(1.0,1000.0 / std::max(first.cols,first.rows));
        cv::Mat small_before,small_after,mask;
        cv::resize(before,small_before,{},scale,scale,cv::INTER_AREA);
        cv::resize(after,small_after,small_before.size(),0,0,cv::INTER_AREA);
        cv::resize(stable,mask,small_before.size(),0,0,cv::INTER_NEAREST);
        cv::Scalar mean,deviation;
        cv::meanStdDev(small_before,mean,deviation,mask);
        if (deviation[0] < 3) throw std::runtime_error("Недостаточно печатных опор для пометок");
        cv::Mat global = cv::Mat::eye(2,3,CV_32F);
        correlation = cv::findTransformECC(small_before,small_after,global,cv::MOTION_EUCLIDEAN,
            cv::TermCriteria(cv::TermCriteria::COUNT | cv::TermCriteria::EPS,60,1e-6),mask);
        const double sx = static_cast<double>(small_before.cols) / before.cols;
        const double sy = static_cast<double>(small_before.rows) / before.rows;
        const double tx = global.at<float>(0,2) / sx, ty = global.at<float>(1,2) / sy;
        if (correlation < 0.85 || std::abs(tx) > 12 || std::abs(ty) > 12 || std::abs(global.at<float>(0,1)) > 0.01)
            throw std::runtime_error("Проходы не удалось совместить для пометок");
        warp = global;
        const double xx = warp.at<float>(0,0), xy = warp.at<float>(0,1);
        const double yx = warp.at<float>(1,0), yy = warp.at<float>(1,1);
        warp.at<float>(0,2) = static_cast<float>(tx + (xx-1)*area.x + xy*area.y);
        warp.at<float>(1,2) = static_cast<float>(ty + yx*area.x + (yy-1)*area.y);
    }
    cv::Mat registered;
    cv::warpAffine(after(area), registered, warp, area.size(), cv::INTER_LINEAR | cv::WARP_INVERSE_MAP, cv::BORDER_CONSTANT, cv::Scalar::all(255));
    cv::Mat old_ink, new_ink;
    cv::compare(binarize(first(area)), 0, old_ink, cv::CMP_EQ);
    cv::compare(binarize(registered), 0, new_ink, cv::CMP_EQ);
    cv::dilate(old_ink, old_ink, cv::getStructuringElement(cv::MORPH_ELLIPSE, {5, 5}));
    cv::Mat delta = new_ink & ~old_ink;
    cv::Mat result(first.size(), CV_8UC4, cv::Scalar::all(0));
    cv::Mat color;
    cv::cvtColor(registered, color, cv::COLOR_GRAY2BGRA);
    color.copyTo(result(area), delta);
    return result;
}
}
