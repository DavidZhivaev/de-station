#pragma once
#include "protected_bank.hpp"
namespace de { class Backend; }
namespace de::vault {
class RemoteStore {
    Backend& backend;
public:
    explicit RemoteStore(Backend& backend);
    Json list();
    Json upload(const Json& revision);
    std::vector<Json> history(const std::string& bank, int after_version = 0);
};
}
