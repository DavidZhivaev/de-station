#include "station.hpp"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <numeric>
#include <random>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>

int main(int argc, char** argv) {
    using namespace de;
    if (argc != 3) return 2;
    cv::setNumThreads(2);
    std::mt19937 random(1580);
    std::uniform_real_distribution<double> noise(-.08,.08);
    std::vector<std::pair<std::vector<double>,double>> training, validation;
    const auto manifest = read_json(argv[1]);
    for (const auto& page : manifest.at("pages")) {
        const auto type = page.at("identity").value("type", "");
        if (type.empty() || !page.contains("image")) continue;
        auto source = cv::imread(page.at("image").get<std::string>(),cv::IMREAD_GRAYSCALE);
        if (source.empty()) continue;
        cv::resize(source,source,{600,850},0,0,cv::INTER_AREA);
        for (int n = 0; n < 60; ++n) {
            cv::Mat image;
            const double scale = 1 + noise(random) * .3;
            auto matrix = cv::getRotationMatrix2D({300,425},noise(random)*10,scale);
            matrix.at<double>(0,2) += noise(random)*60;
            matrix.at<double>(1,2) += noise(random)*85;
            cv::warpAffine(source,image,matrix,source.size(),cv::INTER_LINEAR,cv::BORDER_CONSTANT,cv::Scalar(255));
            for (int mark = 0; mark < n % 15; ++mark) {
                const cv::Point start(60 + random()%480, 150 + random()%550);
                cv::line(image,start,start+cv::Point(30+random()%150,static_cast<int>(random()%60)-30),cv::Scalar(40 + random()%140),1+random()%3);
            }
            if (n%3 == 0) cv::GaussianBlur(image,image,{5,5},.8);
            auto sample = std::make_pair(side_features(image),type == "blan2" ? 1.0 : 0.0);
            (n < 45 ? training : validation).push_back(std::move(sample));
        }
    }
    if (training.size() < 200) return 3;
    std::vector<std::vector<double>> hidden(8,std::vector<double>(1281));
    std::vector<double> output(9);
    for (auto& row : hidden) for (auto& value : row) value = noise(random);
    for (auto& value : output) value = noise(random);
    std::vector<size_t> order(training.size()); std::iota(order.begin(),order.end(),0);
    for (int epoch = 0; epoch < 500; ++epoch) {
        std::shuffle(order.begin(),order.end(),random);
        for (const auto index : order) {
            const auto& [values,label] = training[index];
            double activations[8]; double sum = output[8];
            for (size_t h = 0; h < 8; ++h) {
                double input = hidden[h][1280];
                for (size_t i = 0; i < values.size(); ++i) input += hidden[h][i] * values[i];
                activations[h] = std::tanh(input); sum += output[h]*activations[h];
            }
            const double delta = (1/(1+std::exp(-std::clamp(sum,-40.0,40.0))) - label) * .001;
            for (size_t h = 0; h < 8; ++h) {
                const double change = delta*output[h]*(1-activations[h]*activations[h]);
                for (size_t i = 0; i < values.size(); ++i) hidden[h][i] -= change*values[i];
                hidden[h][1280] -= change;
                output[h] -= delta*activations[h];
            }
            output[8] -= delta;
        }
    }
    Json model{{"version",1},{"hidden",hidden},{"output",output},{"features","header64x8 and center24x32, threshold180"},{"training_samples",training.size()},{"validation_samples",validation.size()}};
    int errors = 0, uncertain = 0;
    for (const auto& [values,label] : validation) {
        double sum = output[8];
        for (size_t h = 0; h < 8; ++h) {
            double input = hidden[h][1280];
            for (size_t i = 0; i < values.size(); ++i) input += hidden[h][i]*values[i];
            sum += output[h]*std::tanh(input);
        }
        const double chance = 1/(1+std::exp(-sum));
        errors += (chance > .5) != (label > .5);
        uncertain += chance > .02 && chance < .98;
    }
    model["synthetic_validation_errors"] = errors; model["synthetic_validation_uncertain"] = uncertain;
    write_json(argv[2],model);
    std::cout << Json{{"training",training.size()},{"validation",validation.size()},{"errors",errors},{"uncertain",uncertain}}.dump() << '\n';
    return errors ? 4 : 0;
}
