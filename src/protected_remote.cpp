#include "station.hpp"
#include "protected_remote.hpp"

namespace de::vault {
RemoteStore::RemoteStore(Backend& connection) : backend(connection) {}
Json RemoteStore::list() { return backend.request("GET","/protected-banks/banks"); }
Json RemoteStore::upload(const Json& revision) {
    try { return backend.request("POST","/protected-banks/revisions",revision); }
    catch (const ApiError& error) {
        if (error.status==409 && error.response.is_object() && error.response.value("hash","")==revision_hash(revision) && error.response.value("conflict",false)) return error.response;
        throw;
    }
}
std::vector<Json> RemoteStore::history(const std::string& bank,int after_version) {
    if (bank.size()!=32 || bank.find_first_not_of("0123456789abcdef")!=std::string::npos || after_version<0) throw std::runtime_error("Неверный банк");
    std::vector<Json> result; std::string head;
    for (size_t page=0;page<10000;++page) {
        const auto response=backend.request("GET","/protected-banks/banks/"+bank+"/history?after_version="+std::to_string(after_version));
        if (head.empty()) head=response.at("head"); else if (head!=response.at("head").get<std::string>()) throw std::runtime_error("Банк изменился во время синхронизации; повторите чтение");
        for (const auto& revision : response.at("history")) result.push_back(revision);
        if (response.at("next_version").is_null()) return result;
        const auto next=response.at("next_version").get<int>(); if (next<=after_version) throw std::runtime_error("История не продвигается"); after_version=next;
    }
    throw std::runtime_error("Превышен размер истории");
}
}
