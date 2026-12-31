#pragma once

#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>
#include <opencv2/core.hpp>
#include <opencv2/dnn.hpp>

namespace de {
using Json = nlohmann::json;
using Path = std::filesystem::path;
using Probs = std::map<std::string, double>;

Json read_json(const Path& path);
void ensure_directory(const Path& path);
void write_json(const Path& path, const Json& value);
void write_bytes(const Path& path, const std::string& value);
std::string base64(const std::vector<unsigned char>& bytes);
std::string digest(std::string_view bytes);
std::string file_digest(const Path& path);
std::string image_pdf(const std::vector<cv::Mat>& pages, const std::string& title);
std::vector<std::string> letters(const std::string& text);
bool decimal(const std::string& text, size_t length);
cv::Mat gray_image(const cv::Mat& image);
bool blank_page(const cv::Mat& image);

struct Resources {
    unsigned cores = 1;
    unsigned page_workers = 1;
    unsigned recognition_workers = 1;
    unsigned cv_threads = 1;
    size_t queue_limit = 2;
    uint64_t memory_available = 0;
    Json json() const;
};
Resources resources();

class TaskPool {
    struct State;
    std::unique_ptr<State> state_;
public:
    TaskPool(unsigned workers, size_t capacity);
    ~TaskPool();
    void submit(std::function<void(size_t)> task);
    void finish();
};

struct Cell {
    Probs probs;
    bool empty = false;
    bool filled = false;
    bool disagreement = false;
    double ink = 0;
    std::string value() const;
    double probability(const std::string& symbol) const;
    Json json() const;
    static Cell from_json(const Json& data);
};
using Field = std::vector<Cell>;
std::string greedy(const Field& cells);
bool blank(const Field& cells);
Field field_from_json(const Json& data);
Json field_json(const Field& cells);
double field_score(const Field& cells, const std::string& text, bool allow_gaps = false);

class Geometry {
    Json data_;
public:
    explicit Geometry(const Path& path);
    const Json& data() const { return data_; }
    bool known(const std::string& type) const;
    bool title(const std::string& type) const;
    cv::Size size() const;
    std::vector<std::string> types() const;
    std::vector<cv::Point2f> markers(const std::string& type) const;
    cv::Rect cell_rect(const std::string& type, const std::string& field, const Json& center) const;
};

struct Alignment {
    cv::Mat image;
    cv::Mat full_image;
    cv::Mat matrix;
    std::string layout;
    int matched = 0;
    int expected = 0;
    double residual = 0;
    bool valid() const { return !image.empty(); }
    Json json() const;
};
Alignment align_page(const cv::Mat& image, const Geometry& geometry, const std::string& type = "", bool include_full = true);
cv::Mat binarize(const cv::Mat& image);
cv::Mat annotation_difference(const cv::Mat& first, const cv::Mat& second, cv::Rect area);

struct Identity {
    std::string type;
    std::string code;
    std::string work;
    std::string source;
    std::vector<std::string> barcodes;
    bool conflict = false;
    bool valid() const { return !type.empty() && !work.empty() && !conflict; }
    Json json() const;
};
std::vector<double> side_features(const cv::Mat& image);
double side_probability(const cv::Mat& image, const Json& model);
Json trial_scan(const Path& input, const Path& output, const Path& data);
Identity quick_codes(const cv::Mat& image, const Geometry& geometry);
Identity parse_qr(const std::string& text, const Geometry& geometry);
Identity decode_codes(const cv::Mat& original, const Alignment& aligned, const Geometry& geometry);
void recover_identity(Identity& identity, const Json& state, const std::string& work,
                      const std::set<std::string>& observed_types);

class Recognition {
    struct Model {
        cv::dnn::Net net;
        std::vector<std::string> labels;
        int size = 0;
        int box = 0;
        double temperature = 1;
    };
    std::map<std::string, Model> models_;
    Model& model(const std::string& name);
    Path directory_;
public:
    explicit Recognition(Path directory);
    std::vector<Cell> predict(const std::vector<cv::Mat>& images, const std::string& name = "num10",
                              const std::string& allowed = "", const std::vector<cv::Rect>& owners = {});
    Json page(const cv::Mat& image, const Geometry& geometry, const std::string& type);
};
cv::Mat prepare_symbol(const cv::Mat& gray, int size, int box, bool universal);
Probs combine(const Probs& specialist, const Probs& universal);

struct Page {
    Identity identity;
    std::map<std::string, Field> fields;
    Path image;
    Json json() const;
    static Page from_json(const Json& value);
    const Field& field(const std::string& name) const;
};

struct Ranked {
    std::string code;
    double score = -1000;
};
std::vector<Ranked> rank_codes(const Field& cells, const std::vector<std::string>& codes, size_t limit = 8);
std::vector<int> assign(const std::vector<std::vector<double>>& costs);
std::vector<double> assignment_margins(const std::vector<std::vector<double>>& costs, const std::vector<int>& assignment);
void suppress_grid(cv::Mat& gray, const Geometry& geometry, const std::string& type);
Json device_selection(const Json& devices, const std::string& preferred);
Json link_pages(const std::vector<Page>& pages, const Geometry& geometry, const Json& codebook,
                const Json& reserve, const Json& state);
Json protocol_links(const std::vector<Page>& pages, const Json& chains, const std::set<std::string>& completed = {},
                    const Json& book = Json::array(), const Json& state = Json::object());
Json verdicts(const Page& page, const Json& config, const Geometry* geometry = nullptr);

class Scanner {
public:
    Scanner();
    ~Scanner();
    Scanner(const Scanner&) = delete;
    Scanner& operator=(const Scanner&) = delete;
    Json devices(bool include_incompatible = false) const;
    Json probe(const std::string& device) const;
    Json options(const std::string& device) const;
    Json scan(const std::string& device, const Json& requested, const Path& folder, int count);
};
Json scanner_profile(const Json& catalog, const std::string& os, const std::string& name);

struct ApiError : std::runtime_error {
    long status;
    Json response;
    explicit ApiError(long value, Json body = nullptr) : std::runtime_error("API вернул HTTP " + std::to_string(value)), status(value), response(std::move(body)) {}
};

class Backend {
    struct Transport;
    std::string base_;
    std::string token_;
    std::shared_ptr<Transport> transport_;
public:
    Backend(std::string base, std::string token);
    Json request(const std::string& method, const std::string& path, const Json& body = nullptr) const;
    std::string download(const std::string& path) const;
    Json print_pdf(const std::string& printer, const std::string& path, int extra_count = 0) const;
};

Json process_session(const Path& input, const Path& output, const Path& data,
                     const Json& state, const std::string& work, Backend* backend = nullptr, bool streaming = false);
void register_session(const Path& directory);
void recover_sessions();
Json pending_sessions();
Json prepare_session(const Path& directory, const Path& data, Backend* backend = nullptr);
Json resume_session(const Path& directory, const Path& data, Backend* backend = nullptr);
Json identify_page(const Path& directory, const Path& data, const std::string& stem, const std::string& type, const std::string& code, Backend* backend = nullptr);
Json correct_symbol(const Path& directory, const Path& data, const std::string& stem, const std::string& field, size_t index, const std::string& symbol);
Json correct_field(const Path& directory, const Path& data, const std::string& stem, const std::string& field, const std::string& value);
Json deliver_session(const Path& directory, Backend& connection);
Json cleanup_session(const Path& directory);
Json printers();
Json print_options(const std::string& name);
void check_printer(const std::string& name);
Json print_document(const std::string& name, const Path& file, const Json& settings);
Json print_jobs(const std::string& name);
void cancel_print(const std::string& name, int job);
Json make_outbox(const Path& session, const Geometry& geometry, const Json& state, const Json& grading);
}
