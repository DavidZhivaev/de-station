#include "station.hpp"

#include <algorithm>
#include <cmath>
#include <opencv2/imgproc.hpp>

namespace de {
std::vector<double> side_features(const cv::Mat& image) {
    auto gray = gray_image(image);
    if (gray.empty() || gray.cols < 100 || gray.rows < 100) throw std::runtime_error("Недостаточный размер бланка");
    const cv::Rect area(gray.cols / 10, gray.rows * 15 / 100, gray.cols * 8 / 10, gray.rows * 7 / 10);
    cv::Mat ink, small;
    cv::threshold(gray(area), ink, 180, 255, cv::THRESH_BINARY_INV);
    cv::resize(ink, small, {24,32}, 0, 0, cv::INTER_AREA);
    std::vector<double> values;
    cv::Mat header_ink, header;
    cv::threshold(gray(cv::Rect(gray.cols/10,gray.rows*4/100,gray.cols*8/10,gray.rows*8/100)),header_ink,180,255,cv::THRESH_BINARY_INV);
    cv::resize(header_ink,header,{64,8},0,0,cv::INTER_AREA);
    for (int y = 0; y < header.rows; ++y) for (int x = 0; x < header.cols; ++x) values.push_back(std::min(1.0,header.at<unsigned char>(y,x)/64.0));
    for (int y = 0; y < small.rows; ++y) for (int x = 0; x < small.cols; ++x)
        values.push_back(std::min(1.0, small.at<unsigned char>(y,x) / 64.0));
    return values;
}

double side_probability(const cv::Mat& image, const Json& model) {
    const auto values = side_features(image);
    const auto& weights = model.at("hidden");
    const auto& output = model.at("output");
    if (weights.size() != 8 || output.size() != 9) throw std::runtime_error("Повреждена модель стороны бланка");
    double result = output[8];
    for (size_t h = 0; h < weights.size(); ++h) {
        if (weights[h].size() != values.size() + 1) throw std::runtime_error("Неверный размер модели стороны");
        double sum = weights[h][values.size()];
        for (size_t i = 0; i < values.size(); ++i) sum += weights[h][i].get<double>() * values[i];
        result += output[h].get<double>() * std::tanh(sum);
    }
    return 1.0 / (1.0 + std::exp(-std::clamp(result,-40.0,40.0)));
}
}
