#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>
#include <sane/sane.h>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>

namespace {
bool flag(const char* name) { const auto* value = std::getenv(name); return value && std::string(value) != "0"; }
int number(const char* name,int fallback) { const auto* value = std::getenv(name); return value ? std::stoi(value) : fallback; }
struct Handle {
    std::string source = "ADF Front";
    std::string mode = "Gray";
    int resolution = 300;
    bool detection = false;
    size_t cursor = 0;
    size_t position = 0;
    cv::Mat image;
    std::vector<std::filesystem::path> files;
    Handle() {
        const auto* directory = std::getenv("DE_TEST_SCANS");
        if (directory) for (const auto& entry : std::filesystem::directory_iterator(directory))
            if (entry.path().extension() == ".png") files.push_back(entry.path());
        std::sort(files.begin(),files.end());
    }
};
SANE_String_Const modes[]{"Gray","Lineart",nullptr};
SANE_String_Const duplex[]{"ADF Front","ADF Duplex",nullptr};
SANE_String_Const simplex[]{"ADF Front",nullptr};
SANE_Range dpi{300,300,0};
std::array<SANE_Option_Descriptor,5> descriptors{};
const SANE_Device device{"test:duplex","Fixture","Duplex 300","virtual test device"};
const SANE_Device* devices[]{&device,nullptr};
void descriptor(SANE_Option_Descriptor& option,const char* name,SANE_Value_Type type,int size) {
    option = {}; option.name = name; option.title = name; option.desc = name;
    option.type = type; option.size = size; option.unit = SANE_UNIT_NONE;
    option.cap = SANE_CAP_SOFT_SELECT | SANE_CAP_SOFT_DETECT;
}
}

extern "C" {
SANE_Status sane_init(SANE_Int* version,SANE_Auth_Callback) {
    if (version) *version = SANE_VERSION_CODE(1,0,0);
    return SANE_STATUS_GOOD;
}
void sane_exit() {}
SANE_Status sane_get_devices(const SANE_Device*** output,SANE_Bool) { *output = devices; return SANE_STATUS_GOOD; }
SANE_Status sane_open(SANE_String_Const name,SANE_Handle* output) {
    if (std::string(name) != device.name) return SANE_STATUS_INVAL;
    *output = new Handle; return SANE_STATUS_GOOD;
}
void sane_close(SANE_Handle handle) { delete static_cast<Handle*>(handle); }
const SANE_Option_Descriptor* sane_get_option_descriptor(SANE_Handle,int index) {
    if (index < 0 || index >= 5) return nullptr;
    descriptor(descriptors[0],"num-options",SANE_TYPE_INT,sizeof(SANE_Word));
    descriptor(descriptors[1],"source",SANE_TYPE_STRING,64);
    descriptors[1].constraint_type = SANE_CONSTRAINT_STRING_LIST;
    descriptors[1].constraint.string_list = flag("DE_TEST_SIMPLEX") ? simplex : duplex;
    descriptor(descriptors[2],"mode",SANE_TYPE_STRING,32);
    descriptors[2].constraint_type = SANE_CONSTRAINT_STRING_LIST;
    descriptors[2].constraint.string_list = modes;
    descriptor(descriptors[3],"resolution",SANE_TYPE_INT,sizeof(SANE_Word));
    descriptors[3].unit = SANE_UNIT_DPI;
    dpi = {number("DE_TEST_DPI",300),flag("DE_TEST_600") ? 600 : number("DE_TEST_DPI",300),300};
    descriptors[3].constraint_type = SANE_CONSTRAINT_RANGE;
    descriptors[3].constraint.range = &dpi;
    descriptor(descriptors[4],"double-feed-detection",SANE_TYPE_BOOL,sizeof(SANE_Word));
    return &descriptors[static_cast<size_t>(index)];
}
SANE_Status sane_control_option(SANE_Handle opaque,int index,SANE_Action action,void* output,SANE_Int* info) {
    auto& handle = *static_cast<Handle*>(opaque);
    if (info) *info = 0;
    if (index == 0 && action == SANE_ACTION_GET_VALUE) { *static_cast<SANE_Word*>(output) = 5; return SANE_STATUS_GOOD; }
    if (index < 1 || index > 4) return SANE_STATUS_INVAL;
    if (action == SANE_ACTION_GET_VALUE) {
        if (index == 1) std::strcpy(static_cast<char*>(output),handle.source.c_str());
        if (index == 2) std::strcpy(static_cast<char*>(output),handle.mode.c_str());
        if (index == 3) *static_cast<SANE_Word*>(output) = handle.resolution;
        if (index == 4) *static_cast<SANE_Word*>(output) = handle.detection;
        return SANE_STATUS_GOOD;
    }
    if (action != SANE_ACTION_SET_VALUE) return SANE_STATUS_UNSUPPORTED;
    if (index == 1) {
        std::string value = static_cast<char*>(output);
        if (value != "ADF Front" && value != "ADF Duplex") return SANE_STATUS_INVAL;
        if (flag("DE_TEST_SIMPLEX") && value != "ADF Front") return SANE_STATUS_INVAL;
        handle.source = value;
    }
    if (index == 2) {
        std::string value = static_cast<char*>(output);
        if (value != "Gray" && value != "Lineart") return SANE_STATUS_INVAL;
        handle.mode = value;
    }
    if (index == 3) {
        const auto requested = *static_cast<SANE_Word*>(output);
        if (requested != number("DE_TEST_DPI",300) && !(flag("DE_TEST_600") && requested == 600)) return SANE_STATUS_INVAL;
        handle.resolution = flag("DE_TEST_INEXACT") ? 299 : requested;
        if (info && flag("DE_TEST_INEXACT")) *info |= SANE_INFO_INEXACT;
    }
    if (index == 4) handle.detection = *static_cast<SANE_Word*>(output) != 0;
    return SANE_STATUS_GOOD;
}
SANE_Status sane_start(SANE_Handle opaque) {
    auto& handle = *static_cast<Handle*>(opaque);
    if (handle.source != "ADF Duplex" || (handle.resolution != 300 && !(flag("DE_TEST_600") && handle.resolution == 600))) return SANE_STATUS_INVAL;
    if (number("DE_TEST_JAM_AFTER",-1) == static_cast<int>(handle.cursor)) return SANE_STATUS_JAMMED;
    const size_t count = handle.files.empty() ? 4 : handle.files.size();
    if (handle.cursor >= count) return SANE_STATUS_NO_DOCS;
    handle.image = handle.files.empty() ? cv::Mat(900,600,CV_8U,cv::Scalar(255)) : cv::imread(handle.files[handle.cursor].string(),cv::IMREAD_GRAYSCALE);
    if (handle.image.empty()) return SANE_STATUS_IO_ERROR;
    ++handle.cursor; handle.position = 0;
    return SANE_STATUS_GOOD;
}
SANE_Status sane_get_parameters(SANE_Handle opaque,SANE_Parameters* parameters) {
    const auto& image = static_cast<Handle*>(opaque)->image;
    *parameters = {}; parameters->format = SANE_FRAME_GRAY; parameters->last_frame = true; parameters->depth = 8;
    parameters->lines = image.rows; parameters->pixels_per_line = image.cols; parameters->bytes_per_line = image.cols;
    return SANE_STATUS_GOOD;
}
SANE_Status sane_read(SANE_Handle opaque,SANE_Byte* output,SANE_Int maximum,SANE_Int* length) {
    auto& handle = *static_cast<Handle*>(opaque);
    if (handle.position >= handle.image.total()) { *length = 0; return SANE_STATUS_EOF; }
    const auto size = std::min(static_cast<size_t>(maximum),handle.image.total()-handle.position);
    std::memcpy(output,handle.image.data+handle.position,size);
    handle.position += size; *length = static_cast<SANE_Int>(size);
    return SANE_STATUS_GOOD;
}
void sane_cancel(SANE_Handle) {}
SANE_Status sane_set_io_mode(SANE_Handle,SANE_Bool) { return SANE_STATUS_UNSUPPORTED; }
SANE_Status sane_get_select_fd(SANE_Handle,SANE_Int*) { return SANE_STATUS_UNSUPPORTED; }
}
