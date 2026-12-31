#include "station.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <numeric>
#include <queue>
#include <stdexcept>
#include <opencv2/imgcodecs.hpp>

namespace de {
std::vector<Ranked> rank_codes(const Field& cells, const std::vector<std::string>& codes, size_t limit) {
    if (cells.empty() || limit == 0) return {};
    std::vector<std::array<double, 10>> logs(cells.size());
    for (size_t i = 0; i < cells.size(); ++i) for (int digit = 0; digit < 10; ++digit)
        logs[i][digit] = std::log(cells[i].empty || cells[i].filled || cells[i].probs.empty() ? 0.1 :
                                 std::max(1e-6, cells[i].probability(std::string(1, static_cast<char>('0' + digit)))));
    const auto comparison = [](const Ranked& a, const Ranked& b) { return a.score > b.score || (a.score == b.score && a.code < b.code); };
    std::priority_queue<Ranked, std::vector<Ranked>, decltype(comparison)> heap(comparison);
    for (const auto& code : codes) {
        if (!decimal(code, cells.size())) continue;
        double score = 0;
        for (size_t i = 0; i < cells.size(); ++i) score += logs[i][static_cast<size_t>(code[i] - '0')];
        score /= static_cast<double>(cells.size());
        if (heap.size() < limit || score > heap.top().score) {
            heap.push({code, score});
            if (heap.size() > limit) heap.pop();
        }
    }
    std::vector<Ranked> result;
    while (!heap.empty()) { result.push_back(heap.top()); heap.pop(); }
    std::sort(result.begin(), result.end(), comparison);
    return result;
}

std::vector<int> assign(const std::vector<std::vector<double>>& costs) {
    const size_t n = costs.size();
    if (!n) return {};
    const size_t m = costs.front().size();
    if (m < n) throw std::runtime_error("В назначении меньше вариантов, чем полей");
    for (const auto& row : costs) {
        if (row.size() != m) throw std::runtime_error("Неровная матрица назначения");
        for (double cost : row) if (!std::isfinite(cost)) throw std::runtime_error("Неверная стоимость назначения");
    }
    std::vector<double> u(n + 1), v(m + 1);
    std::vector<size_t> p(m + 1), way(m + 1);
    for (size_t i = 1; i <= n; ++i) {
        p[0] = i;
        size_t j0 = 0;
        std::vector<double> minimum(m + 1, 1e12);
        std::vector<bool> used(m + 1);
        do {
            used[j0] = true;
            const size_t i0 = p[j0];
            double delta = 1e12;
            size_t j1 = 0;
            for (size_t j = 1; j <= m; ++j) if (!used[j]) {
                const double current = costs[i0 - 1][j - 1] - u[i0] - v[j];
                if (current < minimum[j]) { minimum[j] = current; way[j] = j0; }
                if (minimum[j] < delta) { delta = minimum[j]; j1 = j; }
            }
            for (size_t j = 0; j <= m; ++j) {
                if (used[j]) { u[p[j]] += delta; v[j] -= delta; }
                else minimum[j] -= delta;
            }
            j0 = j1;
        } while (p[j0] != 0);
        do { const size_t j1 = way[j0]; p[j0] = p[j1]; j0 = j1; } while (j0);
    }
    std::vector<int> assignment(n, -1);
    for (size_t j = 1; j <= m; ++j) if (p[j]) assignment[p[j] - 1] = static_cast<int>(j - 1);
    return assignment;
}

std::vector<double> assignment_margins(const std::vector<std::vector<double>>& costs, const std::vector<int>& assignment) {
    const size_t n = costs.size();
    if (!n) return {};
    if (assignment.size() != n) throw std::runtime_error("Неверное назначение");
    const size_t m = costs.front().size();
    std::set<int> used(assignment.begin(),assignment.end());
    std::vector<std::vector<double>> edge(n,std::vector<double>(n,1e12)), distance;
    std::vector<double> free(n,1e12), margins(n,1e12);
    for (size_t i = 0; i < n; ++i) {
        const double old = costs[i][static_cast<size_t>(assignment[i])];
        for (size_t j = 0; j < n; ++j)
            if (i != j) edge[i][j] = costs[i][static_cast<size_t>(assignment[j])] - old;
        for (size_t j = 0; j < m; ++j) if (!used.contains(static_cast<int>(j))) free[i] = std::min(free[i],costs[i][j] - old);
    }
    distance = edge;
    for (size_t i = 0; i < n; ++i) distance[i][i] = 0;
    for (size_t k = 0; k < n; ++k) for (size_t i = 0; i < n; ++i) for (size_t j = 0; j < n; ++j)
        distance[i][j] = std::min(distance[i][j],distance[i][k]+distance[k][j]);
    for (size_t i = 0; i < n; ++i) {
        double incoming = 0, outgoing = 1e12;
        for (size_t j = 0; j < n; ++j) {
            incoming = std::min(incoming,distance[j][i]);
            outgoing = std::min(outgoing,distance[i][j] + free[j]);
            if (i != j) margins[i] = std::min(margins[i],edge[i][j]+distance[j][i]);
        }
        margins[i] = std::min(margins[i],incoming+outgoing);
    }
    for (auto& margin : margins) margin = std::max(0.0,margin);
    return margins;
}

static bool compatible_digits(const Field& cells, const std::string& code) {
    if (cells.size() != code.size()) return false;
    for (size_t i = 0; i < cells.size(); ++i) {
        const auto& cell = cells[i];
        if (!cell.empty && !cell.filled && cell.probability(code.substr(i,1)) < 0.02 &&
            cell.probability(cell.value()) > 0.85) return false;
    }
    return true;
}

static int evidence(const Field& cells) {
    return static_cast<int>(std::count_if(cells.begin(), cells.end(), [](const auto& c) {
        return !c.empty && !c.filled && !c.probs.empty();
    }));
}

static std::optional<int> integer(const Field& cells, double confidence = 0.65) {
    const auto text = greedy(cells);
    if (text.empty() || text.size() > 6 || !decimal(text, text.size())) return {};
    bool started = false, gap = false;
    for (const auto& cell : cells) {
        if (cell.empty && !cell.filled) { gap |= started; continue; }
        if (gap || cell.filled || cell.probability(cell.value()) < confidence) return {};
        started = true;
    }
    return std::stoi(text);
}

static Json single_edit(const Field& cells, const std::vector<std::string>& book) {
    if (cells.size() != 13) return {};
    const auto text = greedy(cells);
    if ((text.size() != 12 && text.size() != 13) || !decimal(text,text.size()) ||
        std::binary_search(book.begin(),book.end(),text)) return {};
    for (const auto& cell : cells)
        if (cell.filled || (!cell.empty && cell.probability(cell.value()) < 0.9)) return {};
    if (text.size() == 12 && !cells.front().empty && !cells.back().empty) return {};
    std::set<std::string> options;
    for (size_t i = 0; i < 13; ++i) {
        auto trial = text;
        if (text.size() == 12) trial.insert(i,1,'0');
        for (char digit = '0'; digit <= '9'; ++digit) {
            trial[i] = digit;
            if (std::binary_search(book.begin(),book.end(),trial)) options.insert(trial);
        }
    }
    if (options.empty()) return {};
    return {{"observed",text},{"method",text.size() == 12 ? "one_deletion" : "one_substitution"},
            {"options",options},{"uniform_weight",1.0/static_cast<double>(options.size())}};
}

static bool clear_digits(const Field& cells) {
    return std::all_of(cells.begin(),cells.end(),[](const auto& cell) {
        return !cell.filled && (cell.empty || cell.probability(cell.value()) >= 0.9);
    });
}

static bool two_errors(const std::string& observed, const std::string& expected) {
    if (observed.size() == expected.size()) {
        size_t differences = 0;
        for (size_t i = 0; i < expected.size(); ++i) differences += observed[i] != expected[i];
        return differences == 2;
    }
    if (observed.size()+2 != expected.size()) return false;
    size_t i = 0;
    for (char digit : expected) if (i < observed.size() && digit == observed[i]) ++i;
    return i == observed.size();
}

static Json candidates_json(const std::vector<Ranked>& candidates, const std::set<std::string>& scanned, double length) {
    auto result = Json::array();
    double sum = 0;
    for (const auto& candidate : candidates) sum += std::exp((candidate.score-candidates.front().score)*length);
    for (const auto& candidate : candidates)
        result.push_back({{"code",candidate.code},{"score",candidate.score},{"scanned",scanned.contains(candidate.code)},
            {"relative_weight",std::exp((candidate.score-candidates.front().score)*length)/sum}});
    return result;
}

struct Node {
    std::string code;
    const Page* front = nullptr;
    const Page* back = nullptr;
    bool title = false;
    bool duplicate = false;
};

Json link_pages(const std::vector<Page>& pages, const Geometry& geometry, const Json& codebook,
                const Json& reserve, const Json& state) {
    auto all_codes = codebook.get<std::vector<std::string>>();
    if (!std::is_sorted(all_codes.begin(),all_codes.end())) std::sort(all_codes.begin(),all_codes.end());
    std::map<std::string, Node> nodes;
    Json problems = Json::array();
    std::string work = state.value("work_id", "");
    for (const auto& page : pages) {
        const auto& id = page.identity;
        if (!id.valid() || !std::binary_search(all_codes.begin(),all_codes.end(),id.code) || (!work.empty() && id.work != work)) {
            problems.push_back({{"code", id.code}, {"reason", "invalid_identity"}}); continue;
        }
        if (work.empty()) work = id.work;
        if (id.type == "prtcl") continue;
        auto& node = nodes[id.code];
        node.code = id.code;
        const bool back = id.type == "blan2";
        auto& target = back ? node.back : node.front;
        if (target) { node.duplicate = true; problems.push_back({{"code", id.code}, {"reason", "duplicate_side"}}); }
        target = &page;
        node.title |= geometry.title(id.type);
    }
    std::vector<Node*> ordered;
    std::set<std::string> scanned;
    for (auto& [code, node] : nodes) { ordered.push_back(&node); scanned.insert(code); }
    struct Reference { Node* source; Field cells; bool reserve; bool via_last; std::vector<Ranked> ranked; Json repair; };
    std::vector<Reference> references;
    std::map<std::string, std::string> links;
    Json decisions = Json::object();
    std::vector<std::string> reserve_codes;
    std::map<std::string, std::string> reverse;
    for (auto* node : ordered) {
        if (node->duplicate || !node->front) continue;
        const auto& next = node->front->field("next");
        Field cells = next;
        bool override = false, via_last = false;
        if (node->back) {
            const auto& extra = node->back->field("reserve");
            if (!extra.empty() && !blank(extra)) {
                if (greedy(extra) == std::string(9, '0') && field_score(extra, std::string(9, '0')) > -0.3) {
                    links[node->code] = ""; decisions[node->code] = {{"status", "terminal_reserve"}}; continue;
                }
                cells = extra; override = true;
            }
        }
        if (!override && node->title && evidence(next) < 9) {
            const auto count = integer(node->front->field("count"),0.9);
            const auto& last = node->front->field("last");
            if (count && *count == 1 && last.size() == 13 && next.size() == last.size()) {
                auto combined = last;
                if (evidence(last) < 11) {
                    int agreement = 0;
                    for (size_t i = 0; i < next.size(); ++i) {
                        const auto digit = next[i].value();
                        if (digit.empty() || next[i].probability(digit) < 0.9) continue;
                        if (last[i].empty && !last[i].filled) combined[i] = next[i];
                        else if (last[i].probability(digit) >= 0.9) ++agreement;
                    }
                    if (agreement < 3 || evidence(combined) < 12) combined.clear();
                }
                const auto ranked_last = rank_codes(combined,all_codes,2);
                if (ranked_last.size() == 2 && ranked_last[0].score > -0.65 && ranked_last[0].score-ranked_last[1].score > 0.25) {
                    if (compatible_digits(next,ranked_last[0].code) && compatible_digits(last,ranked_last[0].code)) {
                        cells = std::move(combined);
                        via_last = true;
                    }
                }
            }
        }
        if (!override && !via_last && blank(next)) {
            links[node->code] = ""; decisions[node->code] = {{"status", "terminal_empty"}}; continue;
        }
        if (override && reserve_codes.empty()) {
            reserve_codes.reserve(reserve.size());
            for (auto it = reserve.begin(); it != reserve.end(); ++it) {
                const auto& value = it.value().get_ref<const std::string&>();
                reserve_codes.push_back(value);
                reverse[value] = it.key();
            }
        }
        auto ranked = rank_codes(cells, override ? reserve_codes : all_codes);
        if (override) for (auto& candidate : ranked) candidate.code = reverse.at(candidate.code);
        auto repair = override || via_last ? Json() : single_edit(cells,all_codes);
        if (node->title && !override && !via_last && integer(node->front->field("count"),0.9) == 1) {
            const auto& last = node->front->field("last");
            const auto target = greedy(last), observed = greedy(cells);
            if (decimal(target,13) && clear_digits(last) && clear_digits(cells) &&
                std::binary_search(all_codes.begin(),all_codes.end(),target) &&
                !std::binary_search(all_codes.begin(),all_codes.end(),observed)) {
                if (!repair.is_null() && repair.at("options").size() > 1 &&
                    std::find(repair.at("options").begin(),repair.at("options").end(),target) != repair.at("options").end())
                    repair["confirmed_by_last"] = target;
                if (repair.is_null() && two_errors(observed,target))
                    repair = {{"observed",observed},{"method","two_errors_with_last"},{"options",Json::array({target})},{"confirmed_by_last",target}};
            }
        }
        references.push_back({node, std::move(cells), override, via_last, std::move(ranked), std::move(repair)});
    }
    const size_t n = references.size(), m = ordered.size();
    if (n > 1000 || m > 2000) throw std::runtime_error("Стопка слишком велика для одного связывания");
    std::vector<std::vector<double>> costs(n, std::vector<double>(m + n, 1e6));
    for (size_t row = 0; row < n; ++row) {
        const auto& ref = references[row];
        const int written = evidence(ref.cells);
        const bool enough = written >= (ref.reserve ? 6 : 9);
        double null_score = -1.5;
        for (const auto& candidate : ref.ranked) {
            if (scanned.contains(candidate.code)) continue;
            null_score = std::max(null_score, candidate.score - 0.15);
            break;
        }
        costs[row][m + row] = -null_score;
        if (!enough) continue;
        for (size_t col = 0; col < m; ++col) {
            const auto* target = ordered[col];
            if (!target->front || target->duplicate || (target->code == ref.source->code && !ref.source->title)) continue;
            std::string text = target->code;
            if (ref.reserve) {
                if (!reserve.contains(text)) continue;
                text = reserve.at(text).get<std::string>();
            }
            bool repaired = false;
            if (!ref.repair.is_null()) {
                const auto& options = ref.repair.at("options");
                if (ref.repair.contains("confirmed_by_last")) {
                    if (ref.repair.at("confirmed_by_last") != text || target->title) continue;
                } else if (options.size() != 1 || options.front() != text) continue;
                if (!compatible_digits(ref.cells,text)) {
                    if (!target->back || !state.contains("sheet_types") || !state.at("sheet_types").contains(text)) continue;
                    const auto& issued = state.at("sheet_types").at(text);
                    if (issued.value("front","") != target->front->identity.type || issued.value("back","") != "blan2") continue;
                    repaired = true;
                }
            }
            if (!repaired && !compatible_digits(ref.cells,text)) continue;
            const bool confirmed = ref.repair.contains("confirmed_by_last");
            double score = confirmed ? field_score(ref.source->front->field("last"),text) :
                repaired ? -0.8 : field_score(ref.cells, text);
            const double optical_score = score;
            if (!ref.source->title && ref.source->back && target->back && !target->title) {
                const auto source_page = integer(ref.source->back->field("page"));
                const auto target_page = integer(target->back->field("page"));
                if (source_page && target_page) {
                    if (*target_page != *source_page + 1) continue;
                    score += 0.12;
                }
            }
            if (ref.source->title && !target->title) {
                const auto last_score = field_score(ref.source->front->field("last"), target->code);
                const auto count = integer(ref.source->front->field("count"));
                if (!confirmed && !ref.via_last && count && *count == 1 && last_score > -0.5) score += 0.3;
            }
            if (optical_score > -1.9 && score > -1.5) costs[row][col] = -score;
        }
    }
    auto assignment = assign(costs);
    const auto margins = assignment_margins(costs, assignment);
    for (size_t row = 0; row < n; ++row) {
        const auto& ref = references[row];
        const int col = assignment[row];
        Json decision{{"candidates", candidates_json(ref.ranked, scanned,ref.reserve ? 9 : 13)}, {"field", ref.reserve ? "reserve" : ref.via_last ? "last+count" : "next"}};
        if (!ref.repair.is_null()) decision["edit"] = ref.repair;
        if (col < 0 || static_cast<size_t>(col) >= m || costs[row][static_cast<size_t>(col)] > 100) {
            bool missing = ref.ranked.size() >= 2 && !scanned.contains(ref.ranked[0].code) && ref.ranked[0].score > -0.65 &&
                           ref.ranked[0].score - ref.ranked[1].score > 0.25 && evidence(ref.cells) >= (ref.reserve ? 8 : 11);
            if (missing) {
                const auto& code = ref.ranked.front().code;
                missing = compatible_digits(ref.cells,ref.reserve ? reserve.at(code).get<std::string>() : code);
            }
            decision["status"] = missing ? "missing_sheet" : "uncertain_reference";
            if (missing) decision["expected_code"] = ref.ranked[0].code;
            if (!ref.repair.is_null()) {
                const auto& options = ref.repair.at("options");
                if (options.size() > 1) {
                    decision["status"] = "ambiguous_edit";
                    decision.erase("expected_code");
                } else if (!scanned.contains(options.front().get<std::string>())) {
                    decision["status"] = "possible_missing_sheet";
                    decision["suggested_code"] = options.front();
                }
            }
        } else {
            const auto chosen = static_cast<size_t>(col);
            const double margin = margins[row];
            decision["global_margin"] = margin;
            decision["score"] = -costs[row][chosen];
            decision["target"] = ordered[chosen]->code;
            if (margin < 0.22) decision["status"] = "ambiguous_assignment";
            else { decision["status"] = "linked"; links[ref.source->code] = ordered[chosen]->code; }
        }
        decisions[ref.source->code] = decision;
    }
    Json chains = Json::array();
    std::map<std::string, std::string> owners;
    for (auto* node : ordered) {
        if (!node->title || !node->front) continue;
        Json chain{{"title", node->code}, {"blanks", Json::array()}, {"problems", Json::array()}, {"closed", false}};
        std::set<std::string> seen{node->code};
        std::string current = node->code;
        bool closed = false;
        while (links.contains(current)) {
            const auto& next = links.at(current);
            if (next.empty() || next == node->code) { closed = true; break; }
            if (!nodes.contains(next) || nodes.at(next).title || seen.contains(next)) {
                chain["problems"].push_back("cycle_or_foreign_title"); break;
            }
            seen.insert(next); chain["blanks"].push_back(next); current = next;
        }
        if (!closed) chain["problems"].push_back("open_chain");
        for (const auto& code : seen) {
            if (owners.contains(code) && owners[code] != node->code) chain["problems"].push_back("shared_sheet");
            owners[code] = node->code;
            if (!nodes.at(code).front) chain["problems"].push_back("missing_front:" + code);
            if (!nodes.at(code).back) chain["problems"].push_back("missing_back:" + code);
            if (nodes.at(code).duplicate) chain["problems"].push_back("duplicate_side:" + code);
        }
        const auto count = integer(node->front->field("count"));
        if (count && *count != static_cast<int>(chain["blanks"].size())) chain["problems"].push_back("count_mismatch");
        const auto& last = node->front->field("last");
        if (!last.empty() && !blank(last)) {
            auto ranked = rank_codes(last, all_codes, 2);
            if (!compatible_digits(last,current) ||
                (ranked.size() >= 2 && ranked[0].score > -0.6 && ranked[0].score - ranked[1].score > 0.2 && ranked[0].code != current))
            {
                const auto edit = single_edit(last,all_codes);
                const auto& next = node->front->field("next");
                if (count == 1 && clear_digits(next) && greedy(next) == current && !edit.is_null() &&
                    edit.at("options").size() == 1 && edit.at("options").front() == current &&
                    state.contains("sheet_types") && state.at("sheet_types").contains(current))
                    chain["last_edit"] = edit;
                else chain["problems"].push_back("last_mismatch");
            }
        }
        int previous_page = 0;
        for (const auto& code : chain["blanks"]) {
            const auto& child = nodes.at(code.get<std::string>());
            if (child.back) {
                auto number = integer(child.back->field("page"));
                if (number) {
                    if (*number != previous_page + 1) chain["problems"].push_back("page_sequence");
                    previous_page = *number;
                } else ++previous_page;
            }
        }
        chain["closed"] = closed;
        chain["ready"] = closed && chain["problems"].empty();
        chains.push_back(std::move(chain));
    }
    for (const auto& [code, node] : nodes)
        if (!owners.contains(code)) problems.push_back({{"code", code}, {"reason", "orphan_sheet"}});
    if (!state.value("anonymous_check",true)) for (const auto& room : state.value("rooms",Json::array())) {
        const auto expected = room.value("titul_codes",Json::array());
        bool selected = false;
        for (const auto& code : expected) selected |= nodes.contains(code.get<std::string>());
        if (!selected) continue;
        for (const auto& code : expected) {
            const auto value = code.get<std::string>();
            const auto status = state.value("sheets",Json::object()).value(value,"new");
            if (!nodes.contains(value) && status == "new")
                problems.push_back({{"reason","expected_title_not_scanned"},{"code",value},{"room",room.value("room_label","")}});
        }
    }
    bool ready = !chains.empty() && problems.empty();
    for (const auto& chain : chains) ready &= chain.at("ready").get<bool>();
    return {{"work_id", work}, {"ready", ready}, {"chains", chains}, {"links", links}, {"decisions", decisions}, {"problems", problems}};
}

Json protocol_links(const std::vector<Page>& pages, const Json& chains, const std::set<std::string>& completed,
                    const Json& book, const Json& state) {
    struct Row { const Page* page; size_t index; Field reference; int number; std::string attendance; };
    std::vector<Row> rows;
    Json problems = Json::array(), absent = Json::array(), repairs = Json::array();
    std::set<std::pair<std::string,int>> participant_numbers;
    std::map<std::string,int> expected_by_protocol, actual_by_protocol, observed_by_protocol, present_by_protocol;
    std::vector<std::string> titles;
    std::map<std::string, size_t> column_by_code;
    for (const auto& chain : chains) {
        const auto col = titles.size();
        titles.push_back(chain.at("title"));
        column_by_code[titles.back()] = col;
        for (const auto& code : chain.at("blanks")) column_by_code[code.get<std::string>()] = col;
    }
    for (const auto& page : pages) {
        if (page.identity.type != "prtcl") continue;
        if (const auto expected = integer(page.field("participant_count"))) {
            if (expected_by_protocol.contains(page.identity.code) && expected_by_protocol.at(page.identity.code) != *expected)
                problems.push_back({{"reason","protocol_header_count_conflict"},{"code",page.identity.code}});
            expected_by_protocol[page.identity.code] = *expected;
        } else problems.push_back({{"reason","protocol_header_unreadable"},{"code",page.identity.code}});
        if (const auto actual = integer(page.field("actual_count"))) actual_by_protocol[page.identity.code] = *actual;
        std::map<int,int> offsets;
        for (size_t row = 0; row < 100; ++row) {
            const auto& field = page.field("rows." + std::to_string(row) + ".participant_num");
            if (field.empty()) break;
            const auto number = integer(field,0.85);
            if (number && evidence(field) == 3 && *number > static_cast<int>(row)) ++offsets[*number-static_cast<int>(row)];
        }
        int anchor = 0, hits = 0, runner_up = 0;
        for (const auto& [offset,count] : offsets) {
            if (count > hits) { runner_up = hits; hits = count; anchor = offset; }
            else runner_up = std::max(runner_up,count);
        }
        for (size_t row = 0; row < 100; ++row) {
            const auto prefix = "rows." + std::to_string(row) + ".";
            const auto& num = page.field(prefix + "participant_num");
            if (num.empty()) break;
            if (blank(num)) continue;
            auto number = integer(num,0.55);
            const int expected_number = anchor+static_cast<int>(row);
            if (anchor > 0 && hits >= 2 && hits >= runner_up+2 && expected_number <= 999) {
                auto text = std::to_string(expected_number);
                if (text.size() < num.size()) text.insert(0,num.size()-text.size(),'0');
                bool compatible = text.size() == num.size() && field_score(num,text) > -1.9;
                for (size_t i = 0; compatible && i < num.size(); ++i)
                    if (!num[i].empty && !num[i].filled && num[i].probability(num[i].value()) > 0.85 && num[i].probability(text.substr(i,1)) < 0.02) compatible = false;
                if (compatible && (!number || *number != expected_number)) {
                    repairs.push_back({{"page",page.identity.code},{"row",row},{"from",greedy(num)},{"to",expected_number},{"source","printed_sequence"}});
                    number = expected_number;
                }
            }
            if (!number || *number <= 0 || !participant_numbers.insert({page.identity.code,*number}).second) {
                problems.push_back({{"reason", "protocol_participant_number"}, {"page", page.identity.code}, {"row", row}}); continue;
            }
            const auto attended = integer(page.field(prefix + "attended"), 0.75);
            const auto removed = integer(page.field(prefix + "removed"), 0.75);
            std::string attendance;
            if (removed && *removed == 1) attendance = "removed";
            else if (attended && *attended == 1) attendance = "present";
            else if (attended && *attended == 0) attendance = "absent";
            const auto& registration = page.field(prefix + "registration");
            ++observed_by_protocol[page.identity.code];
            if (attendance == "present" || attendance == "removed") ++present_by_protocol[page.identity.code];
            if (completed.contains(digest(page.identity.code+":"+std::to_string(*number)))) continue;
            if (attendance == "absent" && blank(registration)) {
                absent.push_back({{"work_number", *number}, {"attendance", "absent"}, {"protocol_code",page.identity.code}}); continue;
            }
            if (attendance.empty()) problems.push_back({{"reason", "protocol_attendance"}, {"number", *number}});
            if (attendance == "absent" && !blank(registration)) problems.push_back({{"reason","absent_with_registration"},{"number",*number}});
            rows.push_back({&page, row, registration, *number, attendance});
        }
    }
    for (const auto& [code,expected] : expected_by_protocol)
        if (observed_by_protocol[code] != expected) problems.push_back({{"reason","protocol_missing_rows"},{"code",code},{"expected",expected},{"observed",observed_by_protocol[code]}});
    for (const auto& [code,actual] : actual_by_protocol)
        if (present_by_protocol[code] != actual) problems.push_back({{"reason","protocol_actual_count_mismatch"},{"code",code}});
    std::vector<std::string> master;
    std::vector<std::string> missing_codes;
    if (!rows.empty() && !book.empty()) {
        master = book.get<std::vector<std::string>>();
        if (!std::is_sorted(master.begin(),master.end())) std::sort(master.begin(),master.end());
        for (const auto& code : master) if (!column_by_code.contains(code)) missing_codes.push_back(code);
    }
    std::vector<Json> edits(rows.size());
    std::vector<std::vector<double>> costs(rows.size(), std::vector<double>(titles.size() + rows.size(), 1e6));
    for (size_t r = 0; r < rows.size(); ++r) {
        costs[r][titles.size() + r] = 1.4;
        if (evidence(rows[r].reference) < 9) continue;
        const auto missing = rank_codes(rows[r].reference,missing_codes,1);
        if (!missing.empty()) costs[r][titles.size() + r] = std::min(1.4,-missing.front().score+0.15);
        auto& edit = edits[r];
        if (!master.empty()) edit = single_edit(rows[r].reference,master);
        for (const auto& [code, col] : column_by_code) {
            if (!edit.is_null() && (edit.at("options").size() != 1 || edit.at("options").front() != code)) continue;
            if (!compatible_digits(rows[r].reference,code)) {
                if (!edit.is_null() && chains[col].value("ready",false) && state.contains("sheet_types") &&
                    state.at("sheet_types").contains(code)) costs[r][col] = 0.8;
                continue;
            }
            costs[r][col] = std::min(costs[r][col], -field_score(rows[r].reference, code));
        }
    }
    const auto assignment = assign(costs);
    const auto margins = assignment_margins(costs,assignment);
    Json links = Json::object();
    for (size_t r = 0; r < rows.size(); ++r) {
        const auto col = static_cast<size_t>(assignment[r]);
        if (!edits[r].is_null()) {
            auto edit = edits[r];
            edit["protocol_code"] = rows[r].page->identity.code;
            edit["row"] = rows[r].index;
            edit["accepted"] = col < titles.size() && margins[r] >= 0.22;
            repairs.push_back(std::move(edit));
        }
        if (col >= titles.size()) { problems.push_back({{"reason", "protocol_missing_or_uncertain"}, {"code",rows[r].page->identity.code}, {"number", rows[r].number}}); continue; }
        const double margin = margins[r];
        if (margin < 0.22) { problems.push_back({{"reason", "protocol_ambiguous"}, {"code",rows[r].page->identity.code}, {"number", rows[r].number}}); continue; }
        links[titles[col]] = {{"work_number", rows[r].number}, {"attendance", rows[r].attendance}, {"margin", margin}, {"protocol_code",rows[r].page->identity.code}};
    }
    return {{"links",links},{"absent",absent},{"problems",problems},{"repairs",repairs},{"complete",!expected_by_protocol.empty() && problems.empty()}};
}

Json verdicts(const Page& page, const Json& config, const Geometry* geometry) {
    Json points = Json::object(), confidence = Json::object(), problems = Json::array();
    auto read_value = [](const Field& cells, int low, int high) -> std::pair<int, double> {
        if (cells.empty() || blank(cells)) return {-1, 1};
        std::vector<const Cell*> written;
        for (const auto& cell : cells) if (!cell.empty && !cell.filled) written.push_back(&cell);
        double total = 0, best = -1;
        int winner = -1;
        for (int value = low; value <= high; ++value) {
            auto digits = std::to_string(value);
            if (digits.size() < written.size()) digits.insert(0,written.size()-digits.size(),'0');
            if (digits.size() != written.size()) continue;
            double score = 1;
            for (size_t i = 0; i < digits.size(); ++i) score *= written[i]->probability(digits.substr(i, 1));
            total += score;
            if (score > best) { best = score; winner = value; }
        }
        const double posterior = total > 0 ? best / total : 0;
        const double optical = best > 0 && !written.empty() ? std::pow(best,1.0 / static_cast<double>(written.size())) : 0;
        return {winner, std::min(posterior,optical)};
    };
    Json crops = Json::object();
    cv::Mat source;
    if (geometry && std::filesystem::exists(page.image)) source = cv::imread(page.image.string(),cv::IMREAD_GRAYSCALE);
    auto crop = [&](const std::string& key, const std::string& field) {
        if (source.empty() || !geometry->data().contains(page.identity.type)) return;
        const Json* centers = &geometry->data().at(page.identity.type);
        size_t start = 0;
        while (start < field.size()) {
            const auto end = field.find('.',start);
            const auto part = field.substr(start,end == std::string::npos ? std::string::npos : end-start);
            if (centers->is_array()) {
                const auto index = static_cast<size_t>(std::stoul(part));
                if (index >= centers->size()) return;
                centers = &centers->at(index);
            } else {
                if (!centers->contains(part)) return;
                centers = &centers->at(part);
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
        cv::Rect area;
        for (const auto& center : *centers) area |= geometry->cell_rect(page.identity.type,field,center);
        const int margin = 4;
        area = (area + cv::Size(2*margin,2*margin) - cv::Point(margin,margin)) & cv::Rect({},source.size());
        if (area.empty()) return;
        std::vector<unsigned char> bytes;
        if (!cv::imencode(".png",source(area),bytes,{cv::IMWRITE_PNG_COMPRESSION,6})) throw std::runtime_error("Не удалось сохранить фрагмент оценки");
        const auto encoded = base64(bytes);
        if (encoded.size() > 32000) throw std::runtime_error("Фрагмент оценки превышает размер пакета");
        crops[key] = encoded;
    };
    for (size_t row = 0; row < 36; ++row) {
        const auto key = std::to_string(row + 1);
        const auto& cells = page.field("verdict." + std::to_string(row));
        if (cells.empty()) break;
        int low = 0, high = 99;
        if (config.contains("grading_positions") && config.at("grading_positions").contains(key)) {
            const auto& range = config.at("grading_positions").at(key);
            low = static_cast<int>(std::ceil(range.at("min_score").get<double>()));
            high = static_cast<int>(std::floor(range.at("max_score").get<double>()));
        }
        auto [value, probability] = read_value(cells, low, high);
        if (value >= 0 && probability > 0) { points[key] = value; confidence[key] = probability; crop(key,"verdict." + std::to_string(row)); }
        if (!blank(cells) && (value < 0 || probability < 0.8)) problems.push_back("verdict:" + key);
    }
    for (size_t slot = 0; slot < 36; ++slot) {
        const auto prefix = "verdict_corrections." + std::to_string(slot) + ".";
        const auto& position = page.field(prefix + "position");
        if (position.empty()) break;
        if (blank(position) && blank(page.field(prefix + "value"))) continue;
        const auto index = integer(position, 0.8);
        if (!index || *index < 1 || *index > 36) { problems.push_back("correction_position"); continue; }
        const auto key = std::to_string(*index);
        int low = 0, high = 99;
        if (config.contains("grading_positions") && config.at("grading_positions").contains(key)) {
            const auto& range = config.at("grading_positions").at(key);
            low = static_cast<int>(std::ceil(range.at("min_score").get<double>()));
            high = static_cast<int>(std::floor(range.at("max_score").get<double>()));
        }
        auto [value, probability] = read_value(page.field(prefix + "value"), low, high);
        if (value < 0 || probability < 0.8) { problems.push_back("correction_value"); continue; }
        points[key] = value; confidence[key] = probability;
        crop(key,prefix + "value");
    }
    const int required = config.value("task_count",0);
    if (required < 0 || required > 36) problems.push_back("unsupported_task_count");
    for (int position = 1; position <= std::min(36,required); ++position)
        if (!points.contains(std::to_string(position))) problems.push_back("missing_verdict:" + std::to_string(position));
    const auto& checker = page.field("checker_code");
    auto checker_code = greedy(checker);
    if (!blank(checker)) for (const auto& cell : checker)
        if (cell.empty || cell.filled || cell.probability(cell.value()) < 0.8) problems.push_back("checker_code");
    return {{"titul_code", page.identity.code}, {"verdict_points", points}, {"verdict_confidence", confidence},
            {"verdict_crops",crops}, {"checker_code", checker_code}, {"problems", problems}};
}
}
