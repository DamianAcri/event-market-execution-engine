#include "eme/session/replay.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace session = eme::session;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using Nanoseconds = std::chrono::nanoseconds;
using namespace std::chrono_literals;

constexpr std::int64_t first_delta_time_ns = 3000;
constexpr auto spacing = 100us;
constexpr std::size_t burst_size = 32;

struct FixtureDirectory final {
    FixtureDirectory()
        : path{std::filesystem::temp_directory_path() /
               ("eme-paced-replay-" + std::to_string(Clock::now().time_since_epoch().count()))} {
        if (!std::filesystem::create_directory(path)) {
            throw std::runtime_error{"Cannot create replay fixture directory"};
        }
    }
    ~FixtureDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    FixtureDirectory(const FixtureDirectory&) = delete;
    FixtureDirectory& operator=(const FixtureDirectory&) = delete;
    const std::filesystem::path path;
};

void write_json(const std::filesystem::path& path, const Json& value) {
    std::ofstream output{path, std::ios::binary};
    output << value.dump();
    output.close();
    if (!output) { throw std::runtime_error{"Cannot write replay fixture"}; }
}

Json capture_record(std::int64_t time_ns, unsigned stream, std::size_t sequence,
                    std::string_view type, Json message) {
    return {{"generation", 1U}, {"time_ns", time_ns}, {"sequence", sequence},
            {"observed_at_ns", 1'800'000'000'000'000'000LL + time_ns},
            {"payload", {{"type", type}, {"sid", stream}, {"seq", sequence}, {"msg", std::move(message)}}}};
}

session::ReplayInput make_fixture(const std::filesystem::path& root, std::size_t deltas) {
    const auto metadata = Json::parse(R"({"schema_version":1,"metadata_version":11,"venue":"kalshi",
        "markets":[{"id":1,"ticker":"A"},{"id":2,"ticker":"B"}],"constraints":[
        {"id":7,"semantic_version":1,"key":"a-implies-b","provenance":"Synthetic replay benchmark",
         "relationship":{"type":"implication","antecedent":1,"consequent":2}}]})");
    auto records = Json::array();
    records.push_back(capture_record(1000, 1U, 1U, "orderbook_snapshot", Json::parse(R"({"market_ticker":"A",
        "yes_dollars_fp":[["0.7000","5.00"]],"no_dollars_fp":[["0.7500","5.00"]]})")));
    records.push_back(capture_record(2000, 2U, 1U, "orderbook_snapshot", Json::parse(R"({"market_ticker":"B",
        "yes_dollars_fp":[["0.5500","5.00"]],"no_dollars_fp":[["0.6000","2.00"],["0.6500","3.00"]]})")));
    for (std::size_t i = 0; i < deltas; ++i) {
        const auto time_ns = first_delta_time_ns + static_cast<std::int64_t>(i) * 1000;
        records.push_back(capture_record(time_ns, 2U, i + 2U, "orderbook_delta",
            {{"market_ticker", "B"}, {"price_dollars", "0.6000"}, {"side", "no"},
             {"delta_fp", i % 2U == 0U ? "-2.00" : "2.00"}}));
    }
    const auto controls = Json::array({
        {{"before_record", 0U}, {"time_ns", 0U}, {"action", "open"}, {"target", 1U}},
        {{"before_record", records.size()}, {"time_ns", first_delta_time_ns + static_cast<std::int64_t>(deltas) * 1000},
         {"action", "close"}, {"target", 1U}}});
    const auto metadata_path = root / "metadata.json";
    const auto capture_path = root / "capture.json";
    const auto directory = root / "session";
    write_json(metadata_path, metadata);
    write_json(capture_path, {{"schema_version", 1U}, {"source_kind", "synthetic"},
        {"provenance", "paced-replay-v1"}, {"use_yes_price", true}, {"controls", controls},
        {"records", std::move(records)}});
    if (const auto error = session::import_capture(metadata_path, capture_path, directory)) {
        throw std::runtime_error{error->reason};
    }
    auto loaded = session::load_replay(directory, directory / "replay.json");
    if (const auto* error = std::get_if<session::ReplayError>(&loaded)) {
        throw std::runtime_error{error->reason};
    }
    return std::get<session::ReplayInput>(std::move(loaded));
}

struct Timing final {
    Nanoseconds start;
    Nanoseconds end;
};

class PacedObserver final : public session::ReplayObserver {
public:
    PacedObserver(std::size_t count, std::size_t group_size) {
        scheduled_.reserve(count);
        timings_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            scheduled_.push_back(spacing * static_cast<std::int64_t>((i / group_size) * group_size));
        }
    }

    void before(std::int64_t time_ns, const eme::market::MarketState&) override {
        measuring_ = time_ns >= first_delta_time_ns && timings_.size() < scheduled_.size();
        if (!measuring_) { return; }
        if (timings_.empty()) { epoch_ = Clock::now(); }
        const auto due = epoch_ + scheduled_[timings_.size()];
        // Poll the clock for this short benchmark to avoid timer granularity
        // shaping the two workloads differently.
        do {
            started_ = Clock::now();
        } while (started_ < due);
    }

    void after(const session::ReplayFrame& frame, std::span<const eme::opportunity::CandidateEvent>,
               const eme::market::MarketState&) override {
        if (!measuring_) { return; }
        const auto completed = Clock::now();
        if (!frame.applied) { throw std::runtime_error{"Expected an applied market delta"}; }
        timings_.push_back({std::chrono::duration_cast<Nanoseconds>(started_ - epoch_),
                            std::chrono::duration_cast<Nanoseconds>(completed - epoch_)});
    }

    void report(std::ostream& output) const {
        if (timings_.size() != scheduled_.size()) { throw std::runtime_error{"Incomplete timing sample"}; }
        std::vector<Nanoseconds> lateness;
        std::vector<Nanoseconds> service;
        std::vector<Nanoseconds> response;
        std::size_t peak_waiting{};
        for (std::size_t i = 0; i < timings_.size(); ++i) {
            const auto [start, end] = timings_[i];
            lateness.push_back(start - scheduled_[i]);
            service.push_back(end - start);
            response.push_back(end - scheduled_[i]);
            // Count all arrivals due by completion, excluding messages already serviced.
            const auto due_end = std::upper_bound(scheduled_.begin(), scheduled_.end(), end);
            const auto arrived = static_cast<std::size_t>(due_end - scheduled_.begin());
            if (arrived <= i || start < scheduled_[i]) { throw std::runtime_error{"Replay started before arrival"}; }
            peak_waiting = std::max(peak_waiting, arrived - (i + 1U));
        }
        for (auto* values : {&lateness, &service, &response}) {
            std::sort(values->begin(), values->end());
            const auto percentile = [&](std::size_t p) { return (*values)[(values->size() * p + 99U) / 100U - 1U].count(); };
            output << percentile(50U) << ',' << percentile(99U) << ',';
        }
        output << peak_waiting;
    }

private:
    std::vector<Nanoseconds> scheduled_;
    std::vector<Timing> timings_;
    Clock::time_point epoch_;
    Clock::time_point started_;
    bool measuring_{};
};

std::string checked_replay(const session::ReplayInput& input, session::ReplayObserver& observer,
                           std::size_t deltas) {
    std::ostringstream trace;
    const auto result = session::replay(input, observer, &trace);
    if (const auto* error = std::get_if<session::ReplayError>(&result)) { throw std::runtime_error{error->reason}; }
    const auto& summary = std::get<session::ReplaySummary>(result);
    if (summary.records != deltas + 2U || summary.controls != 2U ||
        summary.candidate_events != deltas + 2U || summary.rejected_updates != 0U) {
        throw std::runtime_error{"Unexpected synthetic replay results"};
    }
    return std::move(trace).str();
}
}  // namespace

int main(int argc, const char* const argv[]) {
    try {
        const bool smoke = argc == 2 && std::string_view{argv[1]} == "--smoke";
        if (argc != 1 && !smoke) {
            std::cerr << "Usage: eme_paced_replay_benchmark [--smoke]\n";
            return 2;
        }
        const std::size_t deltas = smoke ? 64U : 4096U;
        const std::size_t pairs = smoke ? 1U : 8U;
        const FixtureDirectory fixture;
        const auto input = make_fixture(fixture.path, deltas);
        session::ReplayObserver unpaced;
        const auto expected = checked_replay(input, unpaced, deltas);
        std::cout << "fixture,pattern,run,deltas,group_size,group_interval_us,dispatch_p50_ns,dispatch_p99_ns,"
                     "service_p50_ns,service_p99_ns,arrival_to_completion_p50_ns,arrival_to_completion_p99_ns,"
                     "max_waiting_updates,journal_sha256\n";
        for (std::size_t run = 0; run < pairs; ++run) {
            for (std::size_t order = 0; order < 2U; ++order) {
                const bool burst = (run + order) % 2U != 0U;
                const std::size_t group_size = burst ? burst_size : 1U;
                PacedObserver observer{deltas, group_size};
                if (checked_replay(input, observer, deltas) != expected) {
                    throw std::runtime_error{"Paced and unpaced replay transcripts differ"};
                }
                std::cout << "paced-replay-v1," << (burst ? "burst" : "regular") << ',' << run << ',' << deltas
                          << ',' << group_size << ',' << (spacing * static_cast<std::int64_t>(group_size)).count() << ',';
                observer.report(std::cout);
                std::cout << ',' << input.session.manifest.journal.sha256 << '\n';
            }
        }
        return std::cout ? 0 : 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
