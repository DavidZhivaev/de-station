#include "station.hpp"

#include <cmath>
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <ZXing/MultiFormatWriter.h>
#include <ZXing/BitMatrix.h>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/calib3d.hpp>
#include <openssl/evp.h>

using namespace de;

static void require(bool condition, const std::string& reason) {
    if (!condition) throw std::runtime_error(reason);
}

static const std::string work = "12345678-1234-4234-8234-123456789abc";

static Field digits(const std::string& text, double probability = 0.96) {
    Field result;
    for (const auto& symbol : letters(text)) {
        Cell cell;
        for (char c = '0'; c <= '9'; ++c) cell.probs[std::string(1, c)] = (1 - probability) / 9;
        cell.probs[symbol] = probability;
        result.push_back(cell);
    }
    return result;
}

static Field empty_field(size_t size) {
    Field cells(size);
    for (auto& cell : cells) cell.empty = true;
    return cells;
}

static Page page(const std::string& code, const std::string& type, const std::string& next = "") {
    Page result;
    result.identity = {type, code, work, "qr", {}, false};
    result.fields["next"] = next.empty() ? empty_field(13) : digits(next);
    return result;
}

static cv::Mat sheet(const Geometry& geometry, const std::string& type, int missing = -1) {
    cv::Mat image(geometry.size(), CV_8U, cv::Scalar(255));
    auto points = geometry.markers(type);
    const int half = 29;
    for (size_t i = 0; i < points.size(); ++i) {
        if (static_cast<int>(i) == missing) continue;
        cv::Point point(cvRound(points[i].x), cvRound(points[i].y));
        cv::rectangle(image, point - cv::Point(half, half), point + cv::Point(half, half), cv::Scalar(0), -1);
    }
    return image;
}

static std::string qr_text(const std::string& code, const std::string& type) {
    std::vector<unsigned char> bytes(32);
    bytes[0] = 1;
    std::copy(type.begin(), type.end(), bytes.begin() + 1);
    uint64_t value = std::stoull(code);
    for (int i = 13; i >= 6; --i) { bytes[static_cast<size_t>(i)] = static_cast<unsigned char>(value & 255); value >>= 8; }
    const std::string hex = "12345678123442348234123456789abc";
    for (size_t i = 0; i < 16; ++i) bytes[14 + i] = static_cast<unsigned char>(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
    const std::string alphabet = "0123456789abcdef";
    std::string text;
    for (auto byte : bytes) { text += alphabet[byte >> 4]; text += alphabet[byte & 15]; }
    return text;
}

static cv::Mat barcode(const std::string& text, ZXing::BarcodeFormat format, int width, int height) {
    ZXing::MultiFormatWriter writer(format);
    writer.setMargin(4);
    const auto bits = writer.encode(text, width, height);
    cv::Mat image(bits.height(), bits.width(), CV_8U);
    for (int y = 0; y < bits.height(); ++y) for (int x = 0; x < bits.width(); ++x)
        image.at<unsigned char>(y, x) = bits.get(x, y) ? 0 : 255;
    return image;
}

static void alignment_cases(const Geometry& geometry) {
    cv::Mat paper(geometry.size(),CV_8U,cv::Scalar(255));
    for (int x = 100; x <= 300; x += 5) {
        for (int y : {439,500,561}) paper.at<uchar>(y,x) = 145;
        paper.at<uchar>(805,x) = 145;
    }
    cv::line(paper,{120,561},{280,561},cv::Scalar(145),1);
    for (int x = 100; x <= 300; x += 5) paper.at<uchar>(379,x) = 145;
    cv::line(paper,{160,500},{180,500},cv::Scalar(25),1);
    cv::line(paper,{170,430},{170,590},cv::Scalar(15),1);
    cv::line(paper,{135,439},{205,509},cv::Scalar(55),1);
    const auto drawing = paper.clone();
    paper.at<uchar>(500,200) = 24;
    paper.at<uchar>(523,203) = 142;
    cv::line(paper,{250,497},{250,510},cv::Scalar(16),2);
    const auto rect = geometry.cell_rect("blan1","next",geometry.data().at("blan1").at("next")[0]);
    for (int i = 0; i < 7; ++i) paper.at<uchar>(rect.y+cvRound(i*2.8*300/72),rect.x) = 155;
    suppress_grid(paper,geometry,"blan1");
    require(paper.at<uchar>(500,140)==255 && paper.at<uchar>(rect.y+35,rect.x)==255,"periodic_print_removed");
    for (int y = 425; y < 815; ++y) for (int x = 100; x <= 300; ++x)
        if (drawing.at<uchar>(y,x) < 90 || y == 805 || (y == 561 && x >= 120 && x <= 280))
            require(paper.at<uchar>(y,x) == drawing.at<uchar>(y,x),"drawing_on_grid_preserved");
    require(paper.at<uchar>(500,155)==145,"protect_segment_endpoint");
    require(paper.at<uchar>(500,200)==24 && paper.at<uchar>(523,203)==142 && paper.at<uchar>(500,250)==16,"handwriting_and_period_preserved");
    for (const auto& type : geometry.types()) {
        const auto upright = sheet(geometry,type);
        for (int angle = 0; angle < 4; ++angle) {
            auto image = upright.clone();
            cv::Point2f reference(700,1100), input = reference;
            if (angle == 1) {
                cv::rotate(image,image,cv::ROTATE_90_CLOCKWISE);
                input = {static_cast<float>(upright.rows-1)-reference.y,reference.x};
            }
            if (angle == 2) {
                cv::rotate(image,image,cv::ROTATE_180);
                input = {static_cast<float>(upright.cols-1)-reference.x,static_cast<float>(upright.rows-1)-reference.y};
            }
            if (angle == 3) {
                cv::rotate(image,image,cv::ROTATE_90_COUNTERCLOCKWISE);
                input = {reference.y,static_cast<float>(upright.cols-1)-reference.x};
            }
            const auto context = type + ":" + std::to_string(angle*90);
            auto aligned = align_page(image,geometry,type,false);
            require(aligned.full_image.empty(),"skip_unused_full_image");
            if (type == "blan1" && angle == 0) {
                const auto full = align_page(image,geometry,type);
                require(!full.full_image.empty() && cv::norm(full.image,aligned.image,cv::NORM_INF) == 0,"identical_ocr_pixels");
            }
            require(aligned.valid(),"alignment:" + context);
            require(aligned.matched == static_cast<int>(geometry.markers(type).size()),"all_markers:" + context);
            require(aligned.residual < 1,"residual:" + context);
            std::vector<cv::Point2f> transformed;
            cv::perspectiveTransform(std::vector<cv::Point2f>{input},transformed,aligned.matrix);
            require(cv::norm(transformed[0]-reference) < 2,"upright_coordinates:" + context);
        }
    }
    for (int missing : {0, 1, 2, 4}) for (int rotation : {0, 1, 2, 3}) {
        auto image = sheet(geometry, "blan1", missing);
        if (rotation == 1) cv::rotate(image, image, cv::ROTATE_90_CLOCKWISE);
        if (rotation == 2) cv::rotate(image, image, cv::ROTATE_180);
        if (rotation == 3) cv::rotate(image, image, cv::ROTATE_90_COUNTERCLOCKWISE);
        auto aligned = align_page(image, geometry, "blan1");
        require(aligned.valid(), "missing_marker:" + std::to_string(missing) + ":" + std::to_string(rotation));
        require(aligned.matched == 5, "five_real_markers");
    }
    auto dirty = sheet(geometry, "blan1");
    auto center = geometry.markers("blan1")[4];
    cv::line(dirty, center, center - cv::Point2f(0, 180), cv::Scalar(0), 4);
    require(align_page(dirty, geometry).valid(), "touching_line");
    auto decoy = sheet(geometry,"blan1",1);
    const auto corner = geometry.markers("blan1")[1] - cv::Point2f(85,0);
    cv::rectangle(decoy,corner-cv::Point2f(29,29),corner+cv::Point2f(29,29),cv::Scalar(0),-1);
    const auto decoy_fit = align_page(decoy,geometry,"blan1");
    require(decoy_fit.valid() && decoy_fit.matched == 5,"decoy_not_corner");
    std::vector<cv::Point2f> header{{1700,225}}, projected;
    cv::perspectiveTransform(header,projected,decoy_fit.matrix);
    require(cv::norm(projected[0]-header[0]) < 2,"decoy_does_not_stretch_header");
    auto original = sheet(geometry,"tit3n");
    const float w = static_cast<float>(original.cols-1), h = static_cast<float>(original.rows-1);
    const std::vector<cv::Point2f> from{{0,0},{w,0},{w,h},{0,h}}, to{{30,15},{w-40,45},{w-8,h-30},{15,h-5}};
    const auto distortion = cv::getPerspectiveTransform(from,to);
    cv::Mat distorted;
    cv::warpPerspective(original,distorted,distortion,original.size(),cv::INTER_LINEAR,cv::BORDER_CONSTANT,cv::Scalar(255));
    const auto perspective_fit = align_page(distorted,geometry,"tit3n");
    require(perspective_fit.valid(),"perspective_alignment");
    cv::perspectiveTransform(header,projected,perspective_fit.matrix*distortion);
    require(cv::norm(projected[0]-header[0]) < 3,"perspective_header_accuracy");
    for (const double scale : {2.0/3,2.0}) {
        cv::Mat resized;
        cv::resize(original,resized,{},scale,scale,cv::INTER_AREA);
        require(align_page(resized,geometry,"tit3n").valid(),"scanner_resolution");
    }
    cv::Mat blank_page(geometry.size(), CV_8U, cv::Scalar(255));
    require(!align_page(blank_page, geometry).valid(), "blank_page_rejected");
    cv::Mat noise(1200, 900, CV_8U);
    cv::RNG random(1234); random.fill(noise, cv::RNG::UNIFORM, 0, 255);
    require(!align_page(noise, geometry).valid(), "noise_rejected");
    cv::Mat clean(1000,700,CV_8U,cv::Scalar(255));
    cv::putText(clean,"PRINTED REFERENCE 12345",{25,120},cv::FONT_HERSHEY_SIMPLEX,1,cv::Scalar(0),2);
    cv::rectangle(clean,{30,30,640,170},cv::Scalar(0),3);
    const auto unchanged = annotation_difference(clean,clean,{100,300,500,500});
    require(cv::norm(unchanged,cv::NORM_INF) == 0,"identical_solution_has_no_annotations");
    auto marked = clean.clone();
    cv::line(marked,{180,500},{480,500},cv::Scalar(0),5);
    cv::Mat displaced;
    cv::Mat shift = (cv::Mat_<double>(2,3) << 1,0,3,0,1,-2);
    cv::warpAffine(marked,displaced,shift,marked.size(),cv::INTER_LINEAR,cv::BORDER_CONSTANT,cv::Scalar(255));
    const auto overlay = annotation_difference(clean,displaced,{100,300,500,500});
    std::vector<cv::Mat> channels; cv::split(overlay,channels);
    require(cv::countNonZero(channels[3]) > 500,"blank_solution_uses_printed_alignment");
    require(cv::countNonZero(channels[3](cv::Rect(0,0,700,300))) == 0,"printed_header_not_annotation");
}

static void runtime_cases() {
    require(digest("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad","sha256");
    const auto limits = resources();
    require(limits.cores && limits.page_workers && limits.recognition_workers && limits.memory_available,"resource_budget");
    std::atomic<int> completed{0};
    TaskPool pool(4,3);
    for (int i = 0; i < 2000; ++i) pool.submit([&](size_t){++completed;});
    pool.finish(); require(completed == 2000,"bounded_queue_drain");
    bool failed = false;
    try { TaskPool failing(2,2); failing.submit([](size_t){throw std::runtime_error("test");}); failing.finish(); }
    catch (const std::exception&) { failed = true; }
    require(failed,"worker_error_propagated");
    cv::Mat image(1000,700,CV_8U,cv::Scalar(255));
    require(blank_page(image),"empty_back");
    image.at<unsigned char>(200,200) = 0;
    require(blank_page(image),"dust_back");
    cv::line(image,{300,300},{330,330},cv::Scalar(230),1);
    require(!blank_page(image),"faint_stroke_not_blank");
    cv::Mat paper(1000,700,CV_8U);
    cv::RNG random(1928); random.fill(paper,cv::RNG::UNIFORM,250,254);
    require(blank_page(paper),"light_paper_texture_is_blank");
    paper.setTo(255);
    auto faint_qr = barcode("faint",ZXing::BarcodeFormat::QRCode,315,315);
    faint_qr.convertTo(faint_qr,CV_8U,1.0/255,254);
    faint_qr.copyTo(paper(cv::Rect(100,100,faint_qr.cols,faint_qr.rows)));
    require(!blank_page(paper),"one_level_qr_is_not_discarded_as_blank");
}

static void code_cases(const Geometry& geometry, const std::string& code) {
    auto text = qr_text(code, "tit3n");
    auto parsed = parse_qr(text, geometry);
    require(parsed.valid() && parsed.code == code && parsed.type == "tit3n" && parsed.work == work, "qr_layout");
    require(!parse_qr(text.substr(2), geometry).valid(), "qr_truncated");
    require(!parse_qr(text.substr(0,60),geometry).valid(),"qr_missing_padding");
    text[1] = '9'; require(!parse_qr(text, geometry).valid(), "qr_version");
    auto image = sheet(geometry, "tit3n");
    auto qr = barcode(qr_text(code, "tit3n"), ZXing::BarcodeFormat::QRCode, 315, 315);
    qr.copyTo(image(cv::Rect(0, 0, qr.cols, qr.rows)));
    auto linear = barcode(code, ZXing::BarcodeFormat::Code128, 1000, 120);
    linear.copyTo(image(cv::Rect(600, 90, linear.cols, linear.rows)));
    auto aligned = align_page(image, geometry);
    auto identity = decode_codes(image, aligned, geometry);
    require(identity.valid() && identity.code == code && !identity.conflict, "qr_and_barcode");
    for (int rotation = 0; rotation < 4; ++rotation) {
        cv::Mat degraded;
        image.convertTo(degraded,CV_8U,0.38,145);
        cv::GaussianBlur(degraded,degraded,{3,3},0.65);
        if (rotation == 1) cv::rotate(degraded,degraded,cv::ROTATE_90_CLOCKWISE);
        if (rotation == 2) cv::rotate(degraded,degraded,cv::ROTATE_180);
        if (rotation == 3) cv::rotate(degraded,degraded,cv::ROTATE_90_COUNTERCLOCKWISE);
        require(decode_codes(degraded,{},geometry).valid(),"low_contrast_rotated_qr");
    }
    auto moved = sheet(geometry,"tit3n");
    qr.copyTo(moved(cv::Rect(moved.cols-qr.cols-2,moved.rows-qr.rows-2,qr.cols,qr.rows)));
    require(decode_codes(moved,{},geometry).valid(),"qr_outside_header");
    auto other = std::to_string(std::stoull(code) + 1);
    auto conflicting = image.clone();
    auto second_qr = barcode(qr_text(other,"blan1"),ZXing::BarcodeFormat::QRCode,315,315);
    second_qr.copyTo(conflicting(cv::Rect(300,conflicting.rows-700,second_qr.cols,second_qr.rows)));
    require(quick_codes(conflicting,geometry).conflict,"multiple_qr_conflict_visible");
    require(decode_codes(conflicting,aligned,geometry).conflict,"multiple_qr_conflict_with_alignment");
    linear = barcode(other, ZXing::BarcodeFormat::Code128, 1000, 120);
    linear.copyTo(image(cv::Rect(600, 90, linear.cols, linear.rows)));
    identity = decode_codes(image, {}, geometry);
    require(identity.conflict, "qr_barcode_conflict:" + identity.json().dump());
    Identity recovered; recovered.code = code; recovered.barcodes.push_back(code);
    Json state{{"work_id", work}, {"sheet_types", {{code, {{"front", "tit3n"}, {"back", "blan2"}}}}}};
    auto unknown = parsed;
    unknown.code = other;
    recover_identity(unknown,state,work,{});
    require(unknown.conflict,"qr_not_issued_for_work");
    recover_identity(recovered, state, work, {});
    require(!recovered.valid(), "two_sides_not_guessed");
    recover_identity(recovered, state, work, {"blan2"});
    require(recovered.valid() && recovered.type == "tit3n", "barcode_complement");
}

static void linking_cases(const Geometry& geometry, const Json& book, const Json& reserve) {
    const auto a = book[0].get<std::string>(), b = book[1].get<std::string>(), c = book[2].get<std::string>();
    auto front = page(a, "tit3n", b);
    auto child = page(b, "blan1");
    std::vector<Page> pages{front, page(a, "blan2"), child, page(b, "blan2")};
    auto result = link_pages(pages, geometry, book, reserve, {{"work_id", work}});
    require(result.at("ready") && result.at("chains")[0].at("blanks")[0] == b, "linked_chain");
    auto replacement = pages;
    replacement[1].fields["reserve"] = digits(reserve.at(b).get<std::string>());
    replacement[0].fields["next"] = digits(c);
    require(link_pages(replacement,geometry,book,reserve,{{"work_id",work}}).at("ready"),"reserve_override");
    pages[0].fields["next"][0] = digits("9")[0];
    require(!link_pages(pages,geometry,book,reserve,{{"work_id",work}}).at("ready"),"wrong_digit_not_averaged");
    Json issued{{"work_id",work},{"sheet_types",{{b,{{"front","blan1"},{"back","blan2"}}}}}};
    require(link_pages(pages,geometry,book,reserve,issued).at("ready"),"unique_substitution_issued");
    auto double_error = pages;
    double_error[0].fields["next"][1] = digits("8")[0];
    require(!link_pages(double_error,geometry,book,reserve,issued).at("ready"),"double_error_requires_support");
    double_error[0].fields["last"] = digits(b);
    double_error[0].fields["count"] = digits("1");
    require(link_pages(double_error,geometry,book,reserve,issued).at("ready"),"double_error_independent_last");
    auto shifted = pages;
    shifted[0].fields["next"] = digits("100012276721");
    shifted[0].fields["next"].push_back(empty_field(1)[0]);
    require(link_pages(shifted,geometry,book,reserve,issued).at("ready"),"unique_deleted_digit");
    const std::string near = "1000561616169";
    auto tied = std::vector<Page>{page(a,"tit3n","1005561616169"),page(a,"blan2"),page(near,"blan1"),page(near,"blan2")};
    issued["sheet_types"][near] = issued["sheet_types"].at(b);
    const auto unsafe = link_pages(tied,geometry,book,reserve,issued);
    require(!unsafe.at("ready") && unsafe.at("decisions").at(a).at("status") == "ambiguous_edit","distance_two_tie");
    tied[0].fields["last"] = digits(near);
    tied[0].fields["count"] = digits("1");
    require(link_pages(tied,geometry,book,reserve,issued).at("ready"),"tie_resolved_by_last");
    pages[0].fields["next"][0] = empty_field(1)[0];
    require(link_pages(pages,geometry,book,reserve,{{"work_id",work}}).at("ready"),"unreadable_digit_recovered");
    pages[0].fields["next"] = digits(c);
    result = link_pages(pages, geometry, book, reserve, {{"work_id", work}});
    require(!result.at("ready") && result.at("decisions").at(a).at("status") == "missing_sheet", "missing_not_nearest_scanned");
    pages[0].fields["next"] = empty_field(13);
    result = link_pages(pages, geometry, book, reserve, {{"work_id", work}});
    require(!result.at("ready"), "orphan_blocks_submission");
    pages[0].fields["next"] = digits(b);
    for (size_t i = 0; i < b.size(); ++i) if (b[i] != c[i]) {
        auto& probabilities = pages[0].fields["next"][i].probs;
        probabilities.clear(); probabilities[b.substr(i,1)] = 0.5; probabilities[c.substr(i,1)] = 0.5;
    }
    require(!link_pages(pages,geometry,book,reserve,{{"work_id",work}}).at("ready"),"missing_tied_candidate");
    pages.push_back(page(c,"blan1")); pages.push_back(page(c,"blan2"));
    result = link_pages(pages, geometry, book, reserve, {{"work_id", work}});
    require(!result.at("ready") && result.at("decisions").at(a).at("status") == "ambiguous_assignment", "ambiguity_kept");
    auto rescued_front = page(a,"tit3n");
    rescued_front.fields["last"] = digits(b); rescued_front.fields["count"] = digits("1");
    std::vector<Page> rescued{rescued_front,page(a,"blan2"),page(b,"blan1"),page(b,"blan2")};
    auto recovered = link_pages(rescued,geometry,book,reserve,{{"work_id",work}});
    require(recovered.at("ready") && recovered.at("decisions").at(a).at("field") == "last+count","last_and_count_recover_unwritten_next");
    auto partial = rescued;
    partial[0].fields["next"] = digits(b);
    for (size_t i = 0; i < 5; ++i) {
        partial[0].fields["last"][i] = empty_field(1)[0];
        partial[0].fields["next"][12-i] = empty_field(1)[0];
    }
    require(link_pages(partial,geometry,book,reserve,{{"work_id",work}}).at("ready"),"complementary_digits");
    partial[0].fields["next"][6] = digits(b[6] == '9' ? "8" : "9")[0];
    require(!link_pages(partial,geometry,book,reserve,{{"work_id",work}}).at("ready"),"conflicting_overlap");
    rescued[0].fields["last"] = digits(c);
    recovered = link_pages(rescued,geometry,book,reserve,{{"work_id",work}});
    require(!recovered.at("ready") && recovered.at("decisions").at(a).at("status") == "missing_sheet","last_and_count_do_not_invent_missing_sheet");
    auto assignment = assign({{1,2,9},{1.1,8,9}});
    require(assignment == std::vector<int>({1,0}), "global_assignment");
    cv::RNG random(1580);
    for (int sample = 0; sample < 100; ++sample) {
        std::vector<std::vector<double>> costs(4,std::vector<double>(7));
        for (auto& row : costs) for (auto& cost : row) cost = random.uniform(-2.0,5.0);
        const auto solution = assign(costs);
        const auto margins = assignment_margins(costs,solution);
        double optimum = 0;
        for (size_t i = 0; i < solution.size(); ++i) optimum += costs[i][static_cast<size_t>(solution[i])];
        for (size_t forbidden = 0; forbidden < solution.size(); ++forbidden) {
            auto changed = costs; changed[forbidden][static_cast<size_t>(solution[forbidden])] = 1e6;
            const auto alternative = assign(changed);
            double other = 0;
            for (size_t i = 0; i < alternative.size(); ++i) other += changed[i][static_cast<size_t>(alternative[i])];
            require(std::abs(margins[forbidden] - (other - optimum)) < 1e-7,"assignment_margin_parity");
        }
    }
    pages = {front, page(a,"blan2"), child, page(b,"blan2"), page(a,"tit3n",b)};
    require(!link_pages(pages,geometry,book,reserve,{{"work_id",work}}).at("ready"), "duplicate_not_overwritten");
    auto title_only = std::vector<Page>{page(a,"tit3n"),page(a,"blan2")};
    require(link_pages(title_only,geometry,book,reserve,{{"work_id",work}}).at("ready"), "zero_solution_sheets");
    auto gapped_count = title_only;
    gapped_count[0].fields["count"] = digits("100");
    gapped_count[0].fields["count"][1] = empty_field(1)[0];
    require(link_pages(gapped_count,geometry,book,reserve,{{"work_id",work}}).at("ready"),"gapped_count_not_collapsed_to_ten");
    auto gapped_page = std::vector<Page>{front,page(a,"blan2"),child,page(b,"blan2")};
    gapped_page[3].fields["page"] = digits("101");
    gapped_page[3].fields["page"][1] = empty_field(1)[0];
    require(link_pages(gapped_page,geometry,book,reserve,{{"work_id",work}}).at("ready"),"gapped_page_not_collapsed_to_eleven");
    auto filled = empty_field(13);
    for (auto& cell : filled) cell.filled = true;
    require(!blank(filled),"filled_not_terminal");
    auto cross = front; cross.identity.work = "87654321-4321-4321-8321-cba987654321";
    require(!link_pages({cross},geometry,book,reserve,{{"work_id",work}}).at("ready"), "foreign_work");
    auto rank = rank_codes(digits(b), book.get<std::vector<std::string>>(), 2);
    require(rank.size() == 2 && rank[0].code == b && rank[0].score > rank[1].score, "candidate_codebook");
}

static void scanner_cases(const Path& data) {
    const auto choices = Json::array({{{"id","a"},{"name","first"}},{{"id","b"},{"name","second"}}});
    require(!device_selection(choices,"").contains("selected"),"multiple_devices_no_guess");
    require(device_selection(choices,"b").at("selected")=="second","preferred_after_replug");
    require(device_selection(Json::array(),"b").at("status")=="unavailable","disconnected");
    Scanner scanner;
    const auto devices = scanner.devices();
    require(!devices.empty(),"sane_test_device");
    const auto device = devices[0].at("name").get<std::string>();
    require(device.starts_with("test:"),"sane_test_only");
    require(!scanner.options(device).empty(),"sane_options");
    const auto folder = std::filesystem::current_path() / "test-acquisition";
    std::filesystem::remove_all(folder);
    auto result = scanner.scan(device,{{"mode","Gray"},{"resolution",300}},folder,2);
    require(result.at("files").size() == 2,"sane_two_frames");
    auto image = cv::imread(result.at("files")[0].get<std::string>(),cv::IMREAD_UNCHANGED);
    require(!image.empty() && image.channels() == 1,"sane_monochrome_frame");
    result = scanner.scan(device,{{"mode","Gray"},{"resolution",300}},folder,2);
    require(result.at("files")[0].get<std::string>().ends_with("scan-000003.png"),"sane_append");
    bool rejected = false;
    try { scanner.scan(device,{{"mode","missing-mode"}},folder,2); } catch (const std::exception&) { rejected = true; }
    require(rejected,"sane_invalid_option_rejected");
    setenv("DE_TEST_SIMPLEX","1",1);
    require(scanner.devices().empty(),"simplex_not_offered");
    require(!scanner.devices(true)[0].at("capability").at("compatible").get<bool>(),"simplex_explained");
    unsetenv("DE_TEST_SIMPLEX");
    setenv("DE_TEST_DPI","200",1);
    require(scanner.devices().empty(),"non_300_not_offered");
    unsetenv("DE_TEST_DPI");
    setenv("DE_TEST_INEXACT","1",1);
    require(scanner.devices().empty(),"inexact_dpi_not_offered");
    unsetenv("DE_TEST_INEXACT");
    setenv("DE_TEST_JAM_AFTER","1",1);
    rejected = false;
    try { scanner.scan(device,{{"resolution",300}},folder,2); } catch (const std::exception&) { rejected = true; }
    require(rejected,"jam_reported");
    const auto journal = read_json(folder / "acquisition.json");
    require(journal.at("status") == "interrupted" && journal.at("incomplete_pair").get<bool>(),"jam_journal");
    require(journal.at("files").size() == 5,"previous_scans_preserved");
    require(process_session(folder,folder/"waiting",data,Json::object(),"").at("status")=="waiting_for_scanner","no_early_missing");
    const auto live = process_session(folder,folder/"live",data,Json::object(),"",nullptr,true);
    require(live.contains("session") && std::filesystem::exists(folder / "live" / "session.json"),"streaming_processes_saved_sides");
    unsetenv("DE_TEST_JAM_AFTER");
    std::vector<unsigned char> recovered;
    cv::imencode(".png",image,recovered);
    write_bytes(folder / "scan-000006.png.part",std::string(recovered.begin(),recovered.end()));
    result = scanner.scan(device,{{"resolution",300}},folder,2);
    require(result.at("files")[0].get<std::string>().ends_with("scan-000007.png"),"power_failure_resumes_after_complete_partial");
    require(std::filesystem::exists(folder / "scan-000006.png") && !std::filesystem::exists(folder / "scan-000006.png.part"),"complete_partial_recovered");
    require(read_json(folder / "acquisition.json").at("files").size() == 8,"orphan_frame_reconciled");
    write_bytes(folder / ".cancel","");
    rejected = false;
    try { scanner.scan(device,{{"resolution",300}},folder,2); } catch (const std::exception&) { rejected = true; }
    require(rejected && read_json(folder / "acquisition.json").at("cancelled"),"cancel_scan_request_observed");
    require(read_json(folder / "acquisition.json").at("files").size() == 8,"cancel_keeps_completed_sides");
    std::filesystem::remove(folder / ".cancel");
    require(!scanner.probe(device).at("supports600").get<bool>(),"unsupported_600_disabled");
    setenv("DE_TEST_600","1",1);
    require(scanner.probe(device).at("supports600").get<bool>(),"verified_600_enabled");
    result = scanner.scan(device,{{"resolution",600}},folder,2);
    require(result.at("settings").at("resolution") == 600,"retry_scans_at_600");
    require(read_json(folder / "acquisition.json").at("resolutions").at("scan-000009.png") == 600,"retry_resolution_journaled");
    unsetenv("DE_TEST_600");
    rejected = false;
    try { scanner.scan(device,{{"resolution",600}},folder,2); } catch (const std::exception&) { rejected = true; }
    require(rejected,"unsupported_600_rejected");
    const auto catalog = read_json(data / "scanners.json");
    for (const auto& system : catalog) {
        require(system.at("options").size() == 115,"all_scanner_profiles");
        for (const auto& profile : system.at("options"))
            require(!scanner_profile(catalog,system.at("os"),profile.at("name")).empty(),"scanner_profile_lookup");
    }
}

static void protocol_cases(const Path& data, const Geometry& geometry, const Json& book) {
    Recognition recognition(data / "models");
    const auto& rows = geometry.data().at("prtcl").at("rows");
    const double first = rows[0].at("participant_num")[0][1], second = rows[1].at("participant_num")[0][1];
    const double pitch = second-first;
    const double removed = rows[0].at("removed")[0][0], attended = rows[0].at("attended")[0][0], step = attended-removed;
    auto image = sheet(geometry,"prtcl");
    cv::putText(image,"01.01.2026",{60,cvRound(second)},cv::FONT_HERSHEY_SIMPLEX,1.5,cv::Scalar(0),3);
    auto fields = recognition.page(image,geometry,"prtcl");
    require(!fields.contains("rows.0.participant_num"),"footer_not_read_as_table");
    for (const double x : {removed-step/2,(removed+attended)/2,attended+step/2})
        cv::line(image,{cvRound(x),cvRound(first-pitch/2)},{cvRound(x),cvRound(first+pitch/2)},cv::Scalar(0),3);
    for (const double y : {first-pitch/2,first+pitch/2})
        cv::line(image,{cvRound(removed-step/2),cvRound(y)},{cvRound(attended+step/2),cvRound(y)},cv::Scalar(0),3);
    fields = recognition.page(image,geometry,"prtcl");
    require(fields.contains("rows.0.participant_num") && !fields.contains("rows.1.participant_num"),"short_protocol_table_boundaries");
    const auto a = book[0].get<std::string>(), b = book[1].get<std::string>(), proto_code = book[3].get<std::string>();
    auto protocol = page(proto_code,"prtcl");
    protocol.fields["participant_count"] = digits("001"); protocol.fields["actual_count"] = digits("001");
    protocol.fields["rows.0.participant_num"] = digits("001"); protocol.fields["rows.0.registration"] = digits(a);
    protocol.fields["rows.0.attended"] = digits("1"); protocol.fields["rows.0.removed"] = digits("0");
    auto result = protocol_links({protocol},Json::array({{{"title",a},{"blanks",Json::array()}}}));
    require(result.at("complete") && result.at("links").at(a).at("work_number") == 1,"protocol_registration_assignment");
    auto gapped_number = protocol;
    gapped_number.fields["rows.0.participant_num"] = digits("101");
    gapped_number.fields["rows.0.participant_num"][1] = empty_field(1)[0];
    const auto unresolved_number = protocol_links({gapped_number},Json::array({{{"title",a},{"blanks",Json::array()}}}));
    require(!unresolved_number.at("complete") && unresolved_number.at("links").empty(),"gapped_participant_number_not_collapsed");
    auto child_reference = protocol;
    child_reference.fields["rows.0.registration"] = digits(b);
    const auto child_link = protocol_links({child_reference},Json::array({{{"title",a},{"blanks",Json::array({b})}}}),{},Json::array({a,b}));
    require(child_link.at("complete") && child_link.at("links").contains(a),"protocol_solution_reference_keeps_chain_owner");
    for (double probability : {0.2,0.5,0.6}) {
        auto uncertain = protocol;
        auto& reference = uncertain.fields["rows.0.registration"];
        for (size_t i = 0; i < a.size(); ++i) if (a[i] != b[i])
            reference[i].probs = {{a.substr(i,1),1-probability},{b.substr(i,1),probability}};
        const auto missing = protocol_links({uncertain},Json::array({{{"title",a},{"blanks",Json::array()}}}),{},Json::array({a,b}));
        if (probability < 0.5)
            require(missing.at("complete") && missing.at("links").contains(a),"protocol_strong_scanned_candidate_preserved");
        else require(!missing.at("complete") && missing.at("links").empty(),"protocol_missing_candidate_not_replaced_by_scanned");
    }
    auto typo = protocol;
    typo.fields["rows.0.registration"][0] = digits("9")[0];
    require(!protocol_links({typo},Json::array({{{"title",a},{"blanks",Json::array()}}})).at("complete"),"protocol_wrong_digit");
    const Json completed_chain = Json::array({{{"title",a},{"ready",true},{"blanks",Json::array()}}});
    const Json issued_titles{{"sheet_types",{{a,{{"front","tit3n"},{"back","blan2"}}}}}};
    require(protocol_links({typo},completed_chain,{},book,issued_titles).at("complete"),"issued_protocol_edit");
    const auto skipped = protocol_links({protocol},completed_chain,{digest(proto_code+":1")});
    require(skipped.at("links").empty() && skipped.at("complete"),"previously_submitted_protocol_row");
    auto other = protocol; other.identity.code = book[4]; other.fields["rows.0.registration"] = digits(b);
    result = protocol_links({protocol,other},Json::array({{{"title",a},{"blanks",Json::array()}},{{"title",b},{"blanks",Json::array()}}}));
    require(result.at("complete") && result.at("links").size() == 2,"same_number_in_different_protocols");
    auto footer = page(proto_code,"prtcl"); footer.fields["participant_count"] = digits("001");
    result = protocol_links({protocol,footer},Json::array({{{"title",a},{"blanks",Json::array()}}}));
    require(result.at("complete"),"footer_only_continuation_page");
    protocol.fields.erase("participant_count");
    require(!protocol_links({protocol},Json::array()).at("complete").get<bool>(),"unreadable_header_blocks_submission");
    auto sequence = page(proto_code,"prtcl"); sequence.fields["participant_count"] = digits("003"); sequence.fields["actual_count"] = digits("003");
    Json chains = Json::array();
    for (int i = 0; i < 3; ++i) {
        const auto prefix = "rows." + std::to_string(i) + ".";
        sequence.fields[prefix+"participant_num"] = digits("00"+std::to_string(i+1));
        sequence.fields[prefix+"registration"] = digits(book[static_cast<size_t>(i)].get<std::string>());
        sequence.fields[prefix+"attended"] = digits("1"); sequence.fields[prefix+"removed"] = digits("0");
        chains.push_back({{"title",book[static_cast<size_t>(i)]},{"blanks",Json::array()}});
    }
    sequence.fields["rows.1.participant_num"][2].probs = {{"2",0.4},{"9",0.6}};
    result = protocol_links({sequence},chains);
    require(result.at("complete") && result.at("links").at(b).at("work_number") == 2 && result.at("repairs").size() == 1,"printed_sequence_recovers_uncertain_digit");
    auto empty_protocol = page(proto_code,"prtcl"); empty_protocol.fields["participant_count"] = digits("000");
    require(protocol_links({empty_protocol},Json::array()).at("complete"),"empty_room_protocol");
}

static void model_cases(const Path& data) {
    const auto side = read_json(data / "models" / "side.json");
    const cv::Mat paper(800,600,CV_8U,cv::Scalar(255));
    const double probability = side_probability(paper,side);
    require(std::isfinite(probability) && probability >= 0 && probability <= 1,"side_probability_range");
    auto damaged = side; damaged["hidden"][0] = Json::array();
    bool rejected = false;
    try { side_probability(paper,damaged); } catch (const std::exception&) {rejected = true;}
    require(rejected,"side_model_rejects_bad_dimensions");
    auto projected = combine({{"0",0.2},{"О",0.8}}, {{"0",1}});
    require(std::abs(projected["О"] - 0.8) < 1e-9, "homoglyph_projection");
    require(combine({{"В",1}},{{"b",1}}).at("В") > 0.99,"cyrillic_visual_projection");
    projected = combine({{"1",1}}, {{"я",1}});
    require(std::abs(projected["1"] - 0.3) < 1e-9, "unsupported_mass_not_renormalized");
    cv::Mat image(100,70,CV_8U,cv::Scalar(255));
    cv::putText(image,"7",{12,80},cv::FONT_HERSHEY_SIMPLEX,2.6,cv::Scalar(0),4);
    cv::Mat empty(100,70,CV_8U,cv::Scalar(255));
    cv::Mat dots = empty.clone(); cv::circle(dots,{10,10},1,cv::Scalar(0),-1); cv::circle(dots,{50,80},1,cv::Scalar(0),-1);
    Recognition recognition(data / "models");
    cv::Mat canvas(200,200,CV_8U,cv::Scalar(255));
    image.copyTo(canvas(cv::Rect(10,10,image.cols,image.rows)));
    require(!recognition.predict({canvas(cv::Rect(10,10,image.cols,image.rows))})[0].probs.empty(),"strided_cell");
    cv::Mat faint; image.convertTo(faint,CV_8U,0.12,224);
    require(!recognition.predict({faint})[0].empty && !recognition.predict({faint})[0].probs.empty(),"faint_symbol_not_empty");
    for (const auto& name : {"num10","num12","cyr35"}) {
        auto result = recognition.predict({image,empty,dots},name);
        require(!result[0].empty && !result[0].probs.empty(),std::string("model:")+name);
        require(result[1].empty && result[1].probs.empty(),"empty_not_classified");
        require(result[2].empty,"dots_not_letters");
        double total = 0;
        for (const auto& [symbol,value] : result[0].probs) { require(std::isfinite(value) && value >= 0,"finite_probability"); total += value; }
        require(total <= 1.0001,"probability_mass");
    }
    Page page;
    page.identity.code = "1000011111114";
    page.fields["verdict.0"] = empty_field(2);
    require(verdicts(page,Json::object()).at("verdict_points").empty(),"blank_grade_not_zero");
    require(!verdicts(page,{{"task_count",1}}).at("problems").empty(),"required_blank_grade_not_silently_omitted");
    page.fields["verdict.0"] = {empty_field(1)[0],digits("7")[0]};
    auto verdict = verdicts(page,{{"grading_positions",{{"1",{{"min_score",0},{"max_score",9}}}}}});
    require(verdict.at("verdict_points").at("1") == 7,"grade_in_right_cell");
    page.fields["verdict.0"] = {empty_field(1)[0],digits("7",0.01)[0]};
    verdict = verdicts(page,{{"grading_positions",{{"1",{{"min_score",7},{"max_score",7}}}}}});
    require(!verdict.at("problems").empty(),"grade_range_does_not_inflate_confidence");
}

static void session_cases(const Path& data, const Geometry& geometry, const std::string& code) {
    const auto folder = std::filesystem::current_path() / "test-session";
    std::filesystem::remove_all(folder);
    std::filesystem::create_directories(folder);
    std::vector<cv::Mat> images;
    for (const auto& type : {"tit3n","blan2"}) {
        auto image = sheet(geometry,type);
        auto qr = barcode(qr_text(code,type),ZXing::BarcodeFormat::QRCode,315,315);
        qr.copyTo(image(cv::Rect(0,0,qr.cols,qr.rows)));
        auto linear = barcode(code,ZXing::BarcodeFormat::Code128,1000,120);
        linear.copyTo(image(cv::Rect(600,70,linear.cols,linear.rows)));
        images.push_back(image);
    }
    const auto pdf = image_pdf(images,"tit3n");
    write_bytes(folder / "input.pdf",pdf);
    Json state{{"work_id",work},{"anonymous_check",false},{"sheet_types",{{code,{{"front","tit3n"},{"back","blan2"}}}}}};
    auto result = process_session(folder / "input.pdf",folder / "result",data,state,work);
    require(result.at("pages") == 2,"pdf_import_pages");
    auto manifest = read_json(folder / "result" / "session.json");
    require(manifest.at("problems").empty(),"session_no_errors");
    for (const auto& record : manifest.at("pages")) require(!record.contains("problem"),"session_page_no_errors:" + record.value("problem",""));
    require(result.at("ready"),"session_linking_ready");
    const auto stem = manifest.at("pages")[0].at("stem").get<std::string>();
    const auto checkpoint = folder / "result" / "pages" / (stem + ".json");
    const auto modified = std::filesystem::last_write_time(checkpoint);
    result = process_session(folder / "input.pdf",folder / "result",data,state,work);
    require(result.at("ready") && std::filesystem::last_write_time(checkpoint) == modified,"resume_without_repeating_ocr");
    auto corrected = correct_symbol(folder / "result",data,stem,"next",0,"");
    require(corrected.at("ready"),"manual_correction_relinks");
    result = process_session(folder / "input.pdf",folder / "result",data,state,work);
    require(read_json(folder / "result" / "session.json").at("pages")[0].at("corrections").size() == 1,"manual_correction_survives_resume");
    bool invalid_field=false;
    try { correct_field(folder/"result",data,stem,"next","9999999999999"); } catch (const std::exception&) { invalid_field=true; }
    require(invalid_field,"manual_number_requires_master_ids");
    invalid_field=false;
    try { correct_symbol(folder/"result",data,stem,"next",0,"9"); } catch (const std::exception&) { invalid_field=true; }
    require(invalid_field,"single_symbol_cannot_bypass_master_ids");
    correct_field(folder/"result",data,stem,"next",code);
    const auto fixed=read_json(folder/"result/session.json").at("pages")[0].at("fields").at("next");
    for (size_t i=0;i<code.size();++i) require(fixed[i].at("probs").at(code.substr(i,1))==1.0,"manual_number_has_full_confidence");
    correct_field(folder/"result",data,stem,"next","");
    auto revoked = state;
    revoked["sheet_types"] = Json::object();
    require(!make_outbox(folder / "result",geometry,revoked,Json::object()).at("ready"),"outbox_checks_current_issue");
    require(!process_session(folder / "input.pdf",folder / "result",data,revoked,work).at("ready"),"cached_issue_revoked");
    require(process_session(folder / "input.pdf",folder / "result",data,state,work).at("ready"),"cached_issue_restored");
    auto outbox = make_outbox(folder / "result",geometry,state,Json::object());
    require(outbox.at("ready") && outbox.at("first") == 1,"first_round_outbox");
    const auto aligned_path = manifest.at("pages")[0].at("image").get<std::string>();
    write_bytes(aligned_path,"truncated");
    bool damaged = false;
    try { make_outbox(folder/"result",geometry,state,Json::object()); }
    catch (const std::runtime_error&) { damaged = true; }
    require(damaged && !std::filesystem::exists(folder / "result" / "outbox.json"),"corrupted_scan_blocks_stale_export");
    require(process_session(folder/"input.pdf",folder/"result",data,state,work).at("ready"),"recover_corrupt_aligned");
    require(file_digest(aligned_path) == manifest.at("pages")[0].at("image_sha256").get<std::string>(),"recovered_aligned_matches");
    auto single_state = state; single_state["expected_rounds"] = 1; single_state["has_written_part"] = true; single_state["red_marks_important"] = false;
    manifest = read_json(folder / "result" / "session.json");
    manifest["pages"][0]["fields"]["verdict.0"] = field_json(digits("03"));
    write_json(folder / "result" / "session.json",manifest);
    outbox = make_outbox(folder / "result",geometry,single_state,{{"task_count",1}});
    require(outbox.at("ready") && outbox.at("first") == 1 && outbox.at("second") == 1,"single_scan_sends_both_native_results");
    require(read_json(folder / "result" / "outbox.json").at("native_single_round").get<bool>(),"native_single_round_declared");
    require(!read_json(folder / "result" / "outbox.json").at("second").at("entries")[0].at("verdict_crops").at("1").get<std::string>().empty(),"grade_crop_retained_on_server");
    manifest["changed_after_prepare"] = true; write_json(folder / "result" / "session.json",manifest);
    bool stale = false;
    try { Backend unavailable("https://127.0.0.1:1/api","test"); deliver_session(folder / "result",unavailable); }
    catch (const std::exception& error) { stale = std::string(error.what()).find("Сеанс изменился") != std::string::npos; }
    require(stale && !std::filesystem::exists(folder / "result" / "attempt.json"),"stale_outbox_cannot_ack_unsubmitted_scans");
    manifest.erase("changed_after_prepare"); write_json(folder / "result" / "session.json",manifest);
    std::vector<cv::Mat> tiff{images[0],images[1]};
    require(cv::imwritemulti((folder / "input.tiff").string(),tiff),"tiff_fixture");
    result = process_session(folder / "input.tiff",folder / "tiff-result",data,state,work);
    require(result.at("pages") == 2 && result.at("ready"),"tiff_import_pages");
    cv::rectangle(images[0],{0,0,320,320},cv::Scalar(255),-1);
    write_bytes(folder / "lost-qr.pdf",image_pdf(images,"tit3n"));
    result = process_session(folder / "lost-qr.pdf",folder / "recovered",data,state,work);
    require(result.at("ready"),"lost_qr_recovered");
    auto recovered = read_json(folder / "recovered" / "session.json");
    require(recovered.at("pages")[0].at("identity").at("source") == "barcode+backend+complement","recovery_evidence");
    images[1] = images[0];
    images[0] = sheet(geometry,"tit3n");
    auto qr = barcode(qr_text(code,"tit3n"),ZXing::BarcodeFormat::QRCode,315,315);
    qr.copyTo(images[0](cv::Rect(0,0,qr.cols,qr.rows)));
    write_bytes(folder / "duplicate-face.pdf",image_pdf(images,"tit3n"));
    result = process_session(folder / "duplicate-face.pdf",folder / "duplicate",data,state,work);
    require(!result.at("ready"),"duplicate_face_not_invented_as_back");
    images[0] = sheet(geometry,"tit3n");
    images[1] = sheet(geometry,"blan2");
    qr = barcode(qr_text(code,"blan2"),ZXing::BarcodeFormat::QRCode,315,315);
    qr.copyTo(images[1](cv::Rect(0,0,qr.cols,qr.rows)));
    write_bytes(folder / "unreadable.pdf",image_pdf(images,"tit3n"));
    result = process_session(folder / "unreadable.pdf",folder / "manual-id",data,state,work);
    require(!result.at("ready"),"unreadable_not_guessed");
    const auto unidentified = read_json(folder / "manual-id" / "session.json").at("pages")[0].at("stem").get<std::string>();
    bool unknown_rejected = false;
    try { identify_page(folder / "manual-id",data,unidentified,"tit3n","9999999999999"); } catch (const std::exception&) { unknown_rejected = true; }
    require(unknown_rejected,"manual_unknown_code_rejected");
    result = identify_page(folder / "manual-id",data,unidentified,"tit3n",code);
    require(result.at("ready"),"manual_identity_validated_and_recognized");
}

static void orientation_cases(const Path& data, const Geometry& geometry, const Json& book) {
    const auto folder = std::filesystem::current_path() / "test-orientation";
    std::filesystem::remove_all(folder);
    ensure_directory(folder);
    std::vector<cv::Mat> images;
    const std::string first = book[0], second = book[1];
    const std::vector<std::pair<std::string,std::string>> sides{{second,"blan2"},{second,"tit3n"},{first,"tit3n"},{first,"blan2"}};
    const std::array<int,4> rotations{cv::ROTATE_180,cv::ROTATE_90_CLOCKWISE,cv::ROTATE_180,cv::ROTATE_90_COUNTERCLOCKWISE};
    Json state{{"work_id",work},{"anonymous_check",false},{"sheet_types",Json::object()}};
    for (size_t i = 0; i < sides.size(); ++i) {
        const auto& [code,type] = sides[i];
        auto image = sheet(geometry,type);
        const auto qr = barcode(qr_text(code,type),ZXing::BarcodeFormat::QRCode,315,315);
        if (i != 2) qr.copyTo(image(cv::Rect(0,0,qr.cols,qr.rows)));
        const auto linear = barcode(code,ZXing::BarcodeFormat::Code128,1000,120);
        linear.copyTo(image(cv::Rect(600,70,linear.cols,linear.rows)));
        cv::rotate(image,image,rotations[i]);
        images.push_back(image);
        state["sheet_types"][code] = {{"front","tit3n"},{"back","blan2"}};
    }
    require(cv::imwritemulti((folder / "mixed.tiff").string(),images),"mixed_orientation_tiff");
    const auto result = process_session(folder / "mixed.tiff",folder / "session",data,state,work);
    require(result.at("ready") && result.at("chains") == 2,"mixed_orientation_two_complete_chains");
    const auto manifest = read_json(folder / "session" / "session.json");
    for (size_t i = 0; i < sides.size(); ++i) {
        const auto& record = manifest.at("pages")[i];
        require(!record.contains("problem"),"mixed_orientation_no_page_error");
        const auto& identity = record.at("identity");
        require(identity.at("code").get<std::string>() == sides[i].first && identity.at("type").get<std::string>() == sides[i].second,"side_independent_of_position");
        require(record.at("recognized_type").get<std::string>() == sides[i].second,"rotated_side_recognized");
    }
    require(manifest.at("pages")[2].at("identity").at("source") == "barcode+backend+complement","rotated_missing_qr_recovered_without_parity");
    const auto prepared = make_outbox(folder / "session",geometry,state,Json::object());
    require(prepared.at("ready") && prepared.at("first") == 2,"mixed_orientation_outbox");
    const auto outbox = read_json(folder / "session" / "outbox.json");
    for (const auto& entry : outbox.at("first").at("entries")) {
        const auto code = entry.at("titul_code").get<std::string>();
        const auto encoded = entry.at("scan_pdf_base64").get<std::string>();
        std::string pdf(encoded.size()*3/4+3,'\0');
        int length = EVP_DecodeBlock(reinterpret_cast<unsigned char*>(pdf.data()),reinterpret_cast<const unsigned char*>(encoded.data()),static_cast<int>(encoded.size()));
        require(length >= 0,"mixed_orientation_pdf_base64");
        for (auto it = encoded.rbegin(); it != encoded.rend() && *it == '='; ++it) --length;
        pdf.resize(static_cast<size_t>(length));
        const auto path = folder / (code + ".pdf"); write_bytes(path,pdf);
        const auto roundtrip = folder / ("roundtrip-" + code);
        require(process_session(path,roundtrip,data,state,work).at("ready"),"mixed_orientation_pdf_roundtrip");
        const auto pages = read_json(roundtrip / "session.json").at("pages");
        require(pages.size() == 2 && pages[0].at("identity").at("type") == "tit3n" && pages[1].at("identity").at("type") == "blan2","pdf_front_before_back");
        for (const auto& record : pages) require(record.at("identity").at("code").get<std::string>() == code,"pdf_sides_belong_to_same_sheet");
    }
    const auto root = folder/"session";
    auto unknown = manifest;
    auto unreadable = unknown["pages"][0];
    unreadable["stem"] = std::string(64,'f');
    unreadable["identity"] = Identity().json();
    unreadable["problem"] = "unreadable_identity";
    unknown["pages"].push_back(unreadable);
    write_json(root/"session.json",unknown);
    const auto with_unknown = make_outbox(root,geometry,state,Json::object());
    require(with_unknown.at("ready") && with_unknown.at("first") == 2 && with_unknown.at("remaining").size() == 1,"unknown_page_retained_while_valid_chains_send");
    auto pending = manifest;
    pending["pages"][0]["problem"] = "unreadable_identity";
    for (auto& chain : pending["linking"]["chains"]) if (chain["title"] == second) chain["ready"] = false;
    write_json(root/"session.json",pending);
    auto partial = make_outbox(root,geometry,state,Json::object());
    require(partial.at("ready") && partial.at("first")==1 && partial.at("remaining").size()==2,"partial_ready_only");
    auto subset = read_json(root/"outbox.json");
    require(subset.at("first").at("entries")[0].at("titul_code")==first,"partial_right_owner");
    bool failed = false;
    try { Backend offline("https://127.0.0.1:1/api","test"); deliver_session(root,offline); }
    catch (const std::exception&) { failed = true; }
    require(failed && std::filesystem::exists(root/"attempt.json"),"interrupted_delivery_persisted");
    auto attempt = read_json(root/"attempt.json");
    require(attempt.at("sources").empty(),"shared_tiff_retained");
    attempt["status"] = "cleanup_pending";
    auto& batch = attempt["batches"][0];
    const auto key = first+".pdf";
    batch["receipt"] = {{"work_id",work},{"batch_id",batch.at("id")},{"phase","first"},{"request_sha256",batch.at("sha256")},
        {"status","committed"},{"response",{{"processed",1}}},{"files",Json::array({{{"path",key},{"sha256",std::string(64,'0')},{"bytes",1}}})}};
    write_json(root/"attempt.json",attempt);
    bool denied = false;
    try { cleanup_session(root); } catch (const std::exception&) { denied = true; }
    require(denied && std::filesystem::exists(manifest.at("pages")[2].at("original").get<std::string>()),"wrong_receipt_blocks_cleanup");
    batch["receipt"]["files"][0]["sha256"] = batch.at("expected_files").at(key);
    write_json(root/"attempt.json",attempt);
    require(cleanup_session(root).at("remaining")==2,"only_pending_remains");
    require(!std::filesystem::exists(manifest.at("pages")[2].at("original").get<std::string>()) &&
        std::filesystem::exists(manifest.at("pages")[0].at("original").get<std::string>()),"partial_files_removed");
    require(process_session(folder/"mixed.tiff",root,data,state,work).at("pages")==2,"resume_skips_sent_frames");
}

int main(int argc, char** argv) {
    try {
        if (argc < 2 || argc > 3) return 2;
        cv::setNumThreads(2);
        const Path data = argv[1];
        Geometry geometry(data / "geometry.json");
        auto book = read_json(data / "ids.json"), reserve = read_json(data / "reserve.json");
        const std::string mode = argc == 3 ? argv[2] : "all";
        if (mode == "all" || mode == "runtime") { runtime_cases(); std::cout << "runtime passed\n"; }
        if (mode == "all" || mode == "geometry") { alignment_cases(geometry); std::cout << "geometry passed\n"; }
        if (mode == "all" || mode == "codes") { code_cases(geometry,book[0]); std::cout << "codes passed\n"; }
        if (mode == "all" || mode == "linking") { linking_cases(geometry,book,reserve); std::cout << "linking passed\n"; }
        if (mode == "all" || mode == "protocol") { protocol_cases(data,geometry,book); std::cout << "protocol passed\n"; }
        if (mode == "all" || mode == "models") { model_cases(data); std::cout << "models passed\n"; }
        if (mode == "all" || mode == "session") { session_cases(data,geometry,book[0]); std::cout << "session passed\n"; }
        if (mode == "all" || mode == "orientation") { orientation_cases(data,geometry,book); std::cout << "orientation passed\n"; }
        if (mode == "scanner") { scanner_cases(data); std::cout << "scanner passed\n"; }
        require(base64({0,1,2,3}) == "AAECAw==","base64");
        const auto pdf = image_pdf({sheet(geometry,"blan1")},"blan1");
        require(pdf.starts_with("%PDF-1.4") && pdf.find("startxref") != std::string::npos,"pdf");
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
