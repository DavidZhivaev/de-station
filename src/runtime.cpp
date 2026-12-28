#include "station.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <thread>
#include <sched.h>
#include <unistd.h>
#include <openssl/sha.h>
#include <opencv2/imgproc.hpp>

namespace de {
static std::string hexadecimal(const std::array<unsigned char,SHA256_DIGEST_LENGTH>& bytes) {
    std::ostringstream text;
    for (const auto byte : bytes) text << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(byte);
    return text.str();
}

std::string digest(std::string_view bytes) {
    std::array<unsigned char,SHA256_DIGEST_LENGTH> output{};
    SHA256(reinterpret_cast<const unsigned char*>(bytes.data()),bytes.size(),output.data());
    return hexadecimal(output);
}

std::string file_digest(const Path& path) {
    std::ifstream input(path,std::ios::binary);
    if (!input) throw std::runtime_error("Не удалось прочитать файл " + path.string());
    SHA256_CTX context;
    SHA256_Init(&context);
    std::array<char,65536> bytes{};
    while (input) {
        input.read(bytes.data(),static_cast<std::streamsize>(bytes.size()));
        const auto count = input.gcount();
        if (count > 0) SHA256_Update(&context,bytes.data(),static_cast<size_t>(count));
    }
    if (!input.eof()) throw std::runtime_error("Ошибка чтения файла " + path.string());
    std::array<unsigned char,SHA256_DIGEST_LENGTH> output{};
    SHA256_Final(output.data(),&context);
    return hexadecimal(output);
}

static uint64_t read_limit(const Path& path) {
    std::ifstream input(path);
    uint64_t value = 0;
    return input >> value ? value : 0;
}

Resources resources() {
    Resources result;
    result.cores = std::max(1u,std::thread::hardware_concurrency());
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    if (sched_getaffinity(0,sizeof(affinity),&affinity) == 0) result.cores = std::max(1u,static_cast<unsigned>(CPU_COUNT(&affinity)));
    std::ifstream cpu_limit("/sys/fs/cgroup/cpu.max");
    std::string allowed;
    uint64_t period = 0;
    if (cpu_limit >> allowed >> period && allowed != "max" && period > 0) {
        const auto count = std::stoull(allowed);
        result.cores = std::min(result.cores,std::max(1u,static_cast<unsigned>((count+period-1)/period)));
    }
    const auto pages = sysconf(_SC_AVPHYS_PAGES), page_size = sysconf(_SC_PAGESIZE);
    result.memory_available = pages > 0 && page_size > 0 ? static_cast<uint64_t>(pages)*static_cast<uint64_t>(page_size) : 512ULL*1024*1024;
    std::ifstream memory("/proc/meminfo");
    std::string line;
    while (std::getline(memory,line)) if (line.starts_with("MemAvailable:")) {
        std::istringstream entry(line.substr(13)); uint64_t kb = 0;
        if (entry >> kb) result.memory_available = kb*1024;
        break;
    }
    const auto maximum = read_limit("/sys/fs/cgroup/memory.max"), used = read_limit("/sys/fs/cgroup/memory.current");
    if (maximum > 0) result.memory_available = std::min(result.memory_available,maximum > used ? maximum-used : 1);
    const uint64_t budget = result.memory_available*7/10;
    const auto cpu = result.cores >= 8 ? result.cores-1 : result.cores;
    result.page_workers = std::max(1u,std::min(cpu,static_cast<unsigned>(std::min<uint64_t>(budget/(384ULL*1024*1024),cpu))));
    result.recognition_workers = std::max(1u,std::min(std::max(1u,cpu/2),static_cast<unsigned>(std::min<uint64_t>(budget/(512ULL*1024*1024),cpu))));
    result.cv_threads = std::max(1u,cpu/std::max(result.page_workers,2*result.recognition_workers));
    result.queue_limit = std::max<size_t>(2,result.page_workers*2);
    return result;
}

struct TaskPool::State {
    std::mutex mutex;
    std::condition_variable available, space;
    std::deque<std::function<void(size_t)>> tasks;
    std::vector<std::thread> threads;
    std::exception_ptr failure;
    size_t capacity;
    bool closed = false;
    explicit State(size_t size) : capacity(std::max<size_t>(1,size)) {}
};

TaskPool::TaskPool(unsigned workers, size_t capacity) : state_(std::make_unique<State>(capacity)) {
    for (size_t worker = 0; worker < std::max(1u,workers); ++worker) state_->threads.emplace_back([this,worker] {
        while (true) {
            std::function<void(size_t)> task;
            {
                std::unique_lock lock(state_->mutex);
                state_->available.wait(lock,[&] { return state_->closed || !state_->tasks.empty(); });
                if (state_->tasks.empty()) return;
                task = std::move(state_->tasks.front()); state_->tasks.pop_front();
                state_->space.notify_one();
            }
            try { task(worker); }
            catch (...) { std::lock_guard lock(state_->mutex); if (!state_->failure) state_->failure = std::current_exception(); }
        }
    });
}

TaskPool::~TaskPool() {
    if (state_) { try { finish(); } catch (...) {} }
}

void TaskPool::submit(std::function<void(size_t)> task) {
    std::unique_lock lock(state_->mutex);
    state_->space.wait(lock,[&] { return state_->closed || state_->tasks.size() < state_->capacity; });
    if (state_->closed) throw std::runtime_error("Очередь обработки закрыта");
    if (state_->failure) std::rethrow_exception(state_->failure);
    state_->tasks.push_back(std::move(task)); state_->available.notify_one();
}

void TaskPool::finish() {
    {
        std::lock_guard lock(state_->mutex);
        state_->closed = true;
    }
    state_->available.notify_all(); state_->space.notify_all();
    for (auto& thread : state_->threads) if (thread.joinable()) thread.join();
    if (state_->failure) std::rethrow_exception(state_->failure);
}

Json Resources::json() const {
    return {{"cores",cores},{"page_workers",page_workers},{"recognition_workers",recognition_workers},
            {"cv_threads",cv_threads},{"queue_limit",queue_limit},{"memory_available",memory_available}};
}

bool blank_page(const cv::Mat& image) {
    const auto gray = gray_image(image);
    if (gray.rows < 100 || gray.cols < 100) return false;
    double minimum = 0, maximum = 0;
    cv::minMaxLoc(gray,&minimum,&maximum);
    if (minimum >= 240 && maximum == minimum) return true;
    const int border = std::clamp(std::min(gray.cols,gray.rows)/1000,1,4);
    const auto interior = gray(cv::Rect(border,border,gray.cols-2*border,gray.rows-2*border));
    std::array<uint64_t,256> histogram{};
    for (int y = 0; y < interior.rows; ++y) for (int x = 0; x < interior.cols; ++x) ++histogram[interior.at<unsigned char>(y,x)];
    uint64_t accumulated = 0;
    int background = 255;
    for (int value = 0; value < 256; ++value) {
        accumulated += histogram[static_cast<size_t>(value)];
        if (accumulated >= interior.total()*99/100) { background = value; break; }
    }
    if (background < 200) return false;
    cv::Mat ink = interior < background-5;
    if (cv::countNonZero(ink) > std::max(24.0,static_cast<double>(interior.total())*0.000002)) return false;
    cv::Mat labels,stats,centers;
    const int count = cv::connectedComponentsWithStats(ink,labels,stats,centers,8);
    for (int i = 1; i < count; ++i)
        if (stats.at<int>(i,cv::CC_STAT_AREA) > 6 || stats.at<int>(i,cv::CC_STAT_WIDTH) > 3 || stats.at<int>(i,cv::CC_STAT_HEIGHT) > 3) return false;
    cv::Mat floating, background_image, weak;
    interior.convertTo(floating,CV_32F);
    cv::GaussianBlur(floating,background_image,{0,0},8);
    weak = floating < background_image-0.2f;
    cv::morphologyEx(weak,weak,cv::MORPH_OPEN,cv::getStructuringElement(cv::MORPH_RECT,{3,3}));
    const int weak_count = cv::connectedComponentsWithStats(weak,labels,stats,centers,8);
    for (int i = 1; i < weak_count; ++i) {
        const int width = stats.at<int>(i,cv::CC_STAT_WIDTH), height = stats.at<int>(i,cv::CC_STAT_HEIGHT);
        const double area = stats.at<int>(i,cv::CC_STAT_AREA);
        if (width >= 20 && height >= 20 && area >= 40 && area/(static_cast<double>(width)*height) > 0.06 &&
            static_cast<double>(std::max(width,height))/std::min(width,height) < 8) return false;
    }
    return true;
}
}
