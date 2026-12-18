// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/perf_diag.h"

using namespace PerfDiag;

namespace {

// Minimal strict JSON syntax validator (RFC 8259 subset sufficient for the report).
class JsonChecker {
public:
    explicit JsonChecker(const std::string& s) : text{s} {}
    bool Valid() {
        Ws();
        if (!Value()) {
            return false;
        }
        Ws();
        return pos == text.size();
    }

private:
    void Ws() {
        while (pos < text.size() &&
               (text[pos] == ' ' || text[pos] == '\n' || text[pos] == '\t' || text[pos] == '\r')) {
            ++pos;
        }
    }
    bool Lit(const char* l) {
        const std::string s{l};
        if (text.compare(pos, s.size(), s) == 0) {
            pos += s.size();
            return true;
        }
        return false;
    }
    bool Str() {
        if (pos >= text.size() || text[pos] != '"') {
            return false;
        }
        ++pos;
        while (pos < text.size()) {
            const unsigned char ch = static_cast<unsigned char>(text[pos]);
            if (ch == '"') {
                ++pos;
                return true;
            }
            if (ch < 0x20) {
                return false;
            }
            if (ch == '\\') {
                ++pos;
                if (pos >= text.size()) {
                    return false;
                }
                if (text[pos] == 'u') {
                    for (int i = 0; i < 4; ++i) {
                        ++pos;
                        if (pos >= text.size() ||
                            !std::isxdigit(static_cast<unsigned char>(text[pos]))) {
                            return false;
                        }
                    }
                } else if (std::string{"\"\\/bfnrt"}.find(text[pos]) == std::string::npos) {
                    return false;
                }
            }
            ++pos;
        }
        return false;
    }
    bool Num() {
        const std::size_t start = pos;
        if (pos < text.size() && text[pos] == '-') {
            ++pos;
        }
        while (pos < text.size() &&
               (std::isdigit(static_cast<unsigned char>(text[pos])) || text[pos] == '.' ||
                text[pos] == 'e' || text[pos] == 'E' || text[pos] == '+' || text[pos] == '-')) {
            ++pos;
        }
        return pos > start;
    }
    bool Value() {
        Ws();
        if (pos >= text.size()) {
            return false;
        }
        const char ch = text[pos];
        if (ch == '{') {
            ++pos;
            Ws();
            if (pos < text.size() && text[pos] == '}') {
                ++pos;
                return true;
            }
            while (true) {
                Ws();
                if (!Str()) {
                    return false;
                }
                Ws();
                if (pos >= text.size() || text[pos++] != ':') {
                    return false;
                }
                if (!Value()) {
                    return false;
                }
                Ws();
                if (pos < text.size() && text[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < text.size() && text[pos] == '}') {
                    ++pos;
                    return true;
                }
                return false;
            }
        }
        if (ch == '[') {
            ++pos;
            Ws();
            if (pos < text.size() && text[pos] == ']') {
                ++pos;
                return true;
            }
            while (true) {
                if (!Value()) {
                    return false;
                }
                Ws();
                if (pos < text.size() && text[pos] == ',') {
                    ++pos;
                    continue;
                }
                if (pos < text.size() && text[pos] == ']') {
                    ++pos;
                    return true;
                }
                return false;
            }
        }
        if (ch == '"') {
            return Str();
        }
        if (Lit("true") || Lit("false") || Lit("null")) {
            return true;
        }
        return Num();
    }
    const std::string& text;
    std::size_t pos = 0;
};

/// Counts CSV columns of one line honoring quotes.
std::size_t CsvColumns(const std::string& line) {
    std::size_t cols = 1;
    bool quoted = false;
    for (const char ch : line) {
        if (ch == '"') {
            quoted = !quoted;
        } else if (ch == ',' && !quoted) {
            ++cols;
        }
    }
    return cols;
}

Capture Record(const std::function<void()>& body) {
    REQUIRE(Start({{{"model", "test"}}, {{"async", "false (test)"}}}));
    OnFrameBoundary(); // frame boundary that starts the first measured frame
    body();
    Capture c;
    REQUIRE(Stop(c));
    return c;
}

} // namespace

TEST_CASE("PerfDiag: disabled mode records nothing and does no frame bookkeeping",
          "[common][perfdiag]") {
    REQUIRE_FALSE(Recording());
    const u64 before = CurrentFrame();
    {
        ScopedMetric m{Metric::TexDecode};
        Count(Counter::TexUploads, 5);
        CountStartup(StartupCounter::DiskCachePipelinesQueued);
        JitTranslatorCalled();
        TaskSetKind(TaskKind::Pipeline);
        RecordWait(WaitCategory::WaitWorker, before, 0, 5'000'000);
    }
    OnFrameBoundary();
    OnCacheLoadBegin();
    OnCacheLoadEnd();
    REQUIRE(CurrentFrame() == before); // untouched while not recording
    // Nothing was stored: a recording started now sees none of it.
    const Capture c = Record([] {});
    REQUIRE(c.events.empty());
    REQUIRE(c.counters[static_cast<std::size_t>(Counter::TexUploads)] == 0);
}

TEST_CASE("PerfDiag: tasks keep the originating frame id across frames", "[common][perfdiag]") {
    const Capture c = Record([] {
        const u64 origin_frame = CurrentFrame();
        const TaskOrigin origin = BeginSubmit(Pool::Pipeline);
        REQUIRE(origin.frame == origin_frame);
        OnFrameBoundary();
        OnFrameBoundary(); // the task is still queued while two more frames are presented
        std::thread worker{[&] {
            const u64 start = NowNs();
            TaskStarted(origin, start);
            TaskSetKind(TaskKind::Pipeline);
            TaskAddShaderWait(2'000'000);
            TaskAddCreate(3'000'000);
            TaskFinished(origin, start, start + 6'000'000);
        }};
        worker.join();
    });
    const Event* task = nullptr;
    for (const auto& e : c.events) {
        if (e.type == static_cast<u16>(EventType::Task)) {
            task = &e;
        }
    }
    REQUIRE(task != nullptr);
    REQUIRE(task->d == task->frame + 2); // completion frame differs from the originating frame
    REQUIRE(TaskFlagsGetKind(task->flags) == TaskKind::Pipeline);
    REQUIRE((task->c & 0xFFFFFFFFull) == 2000);
    REQUIRE((task->c >> 32) == 3000);
    REQUIRE(task->b <= task->a); // submitted before it started
    const Analysis a = Analyze(c);
    REQUIRE(a.pools[0].cross_frame_tasks == 1);
}

TEST_CASE("PerfDiag: startup and gameplay phases are tagged at submission", "[common][perfdiag]") {
    const Capture c = Record([] {
        TaskOrigin startup_origin;
        {
            ScopedPhase phase{Phase::Startup};
            startup_origin = BeginSubmit(Pool::Shader);
        }
        const TaskOrigin gameplay_origin = BeginSubmit(Pool::Shader);
        REQUIRE(startup_origin.phase == Phase::Startup);
        REQUIRE(gameplay_origin.phase == Phase::Gameplay);
        std::thread worker{[&] {
            const u64 t = NowNs();
            TaskStarted(startup_origin, t);
            TaskMarkFailed();
            TaskFinished(startup_origin, t, t + 1000);
        }};
        worker.join();
    });
    bool found = false;
    for (const auto& e : c.events) {
        if (e.type == static_cast<u16>(EventType::Task)) {
            found = true;
            REQUIRE((e.flags & TASK_FLAG_STARTUP) != 0);
            REQUIRE((e.flags & TASK_FLAG_FAILED) != 0);
            REQUIRE((e.flags & TASK_FLAG_SHADER_POOL) != 0);
        }
    }
    REQUIRE(found);
}

TEST_CASE("PerfDiag: concurrent producers lose and corrupt nothing", "[common][perfdiag]") {
    constexpr int THREADS = 8;
    constexpr int PER_THREAD = 10000;
    const Capture c = Record([] {
        std::vector<std::thread> threads;
        for (int t = 0; t < THREADS; ++t) {
            threads.emplace_back([t] {
                for (int i = 0; i < PER_THREAD; ++i) {
                    // task field carries a unique id, duration 2 ms (>= event threshold)
                    RecordWait(WaitCategory::StreamBuffer, 7,
                               static_cast<u64>(t) * 1'000'000 + static_cast<u64>(i), 2'000'000);
                }
            });
        }
        for (auto& th : threads) {
            th.join();
        }
    });
    REQUIRE(c.dropped_events == 0);
    REQUIRE(c.events.size() == static_cast<std::size_t>(THREADS * PER_THREAD));
    std::set<u64> ids;
    for (const auto& e : c.events) {
        REQUIRE(e.type == static_cast<u16>(EventType::Wait));
        REQUIRE(e.a == 2'000'000);
        REQUIRE(e.frame == 7);
        ids.insert(e.task);
    }
    REQUIRE(ids.size() == c.events.size());
    REQUIRE(std::is_sorted(c.events.begin(), c.events.end(),
                           [](const Event& x, const Event& y) { return x.t_ns < y.t_ns; }));
}

TEST_CASE("PerfDiag: a full event buffer drops and counts instead of blocking",
          "[common][perfdiag]") {
    const Capture c = Record([] {
        for (int i = 0; i < 140000; ++i) {
            RecordWait(WaitCategory::Present, 1, 0, 2'000'000);
        }
    });
    REQUIRE(c.events.size() == (std::size_t{1} << 17));
    REQUIRE(c.dropped_events == 140000 - (std::size_t{1} << 17));
}

TEST_CASE("PerfDiag: start and stop are safe while producers are running", "[common][perfdiag]") {
    REQUIRE_FALSE(Start({}) == false); // first start succeeds
    REQUIRE_FALSE(Start({}));          // already recording
    Capture c;
    REQUIRE(Stop(c));
    REQUIRE_FALSE(Stop(c)); // not recording

    std::atomic<bool> run{true};
    std::vector<std::thread> producers;
    for (int t = 0; t < 4; ++t) {
        producers.emplace_back([&] {
            while (run.load()) {
                RecordWait(WaitCategory::WaitWorker, CurrentFrame(), 0, 2'000'000);
                ScopedMetric m{Metric::TexDecode};
                Count(Counter::TexDecodes);
            }
        });
    }
    bool all_valid = true;
    bool all_started = true;
    for (int i = 0; i < 20; ++i) {
        all_started &= Start({});
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        OnFrameBoundary();
        Capture cap;
        all_started &= Stop(cap);
        for (const auto& e : cap.events) {
            all_valid &= e.type == static_cast<u16>(EventType::Wait);
            if (e.b == static_cast<u64>(WaitCategory::WaitWorker)) {
                all_valid &= e.a == 2'000'000; // no torn records
            }
        }
    }
    run = false;
    for (auto& th : producers) {
        th.join();
    }
    REQUIRE(all_started);
    REQUIRE(all_valid);
}

TEST_CASE("PerfDiag: nested scopes report self time without double counting",
          "[common][perfdiag]") {
    const Capture c = Record([] {
        {
            ScopedMetric outer{Metric::JitRun};
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            {
                ScopedMetric inner{Metric::TexDecode};
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        OnFrameBoundary();
    });
    REQUIRE(c.frames.size() == 1);
    const auto& f = c.frames[0];
    const u32 outer = f.metric_us[static_cast<std::size_t>(Metric::JitRun)];
    const u32 inner = f.metric_us[static_cast<std::size_t>(Metric::TexDecode)];
    REQUIRE(inner >= 19000);
    REQUIRE(outer >= 4500);
    REQUIRE(outer < 15000); // the 20 ms of the inner scope is not counted twice
}

namespace {
Capture MakeSyntheticCapture() {
    Capture c;
    c.info.device = {{"model", "Test \"phone\""}, {"note", "line\nbreak,comma"}};
    c.info.settings = {{"async_shader_compilation", "false"}};
    c.start_ns = 1'000'000'000;
    c.stop_ns = c.start_ns + 10'000'000'000ull;
    c.first_frame_id = 1;
    u64 t = c.start_ns;
    for (u64 i = 1; i <= 100; ++i) {
        FrameRecord f{};
        f.id = i;
        f.start_ns = t;
        const bool stall = i == 50;
        const u64 dur = stall ? 600'000'000ull : 30'000'000ull;
        f.end_ns = t + dur;
        if (stall) {
            f.metric_us[static_cast<std::size_t>(Metric::WaitWorker)] = 550'000;
        }
        f.metric_us[static_cast<std::size_t>(Metric::JitRun)] = 12'000;
        t += dur;
        c.frames.push_back(f);
    }
    const u64 stall_start = c.frames[49].start_ns;
    auto push_wait = [&](WaitCategory cat, u64 end, u64 dur, u64 frame, u64 task) {
        Event e{};
        e.t_ns = end;
        e.frame = frame;
        e.task = task;
        e.a = dur;
        e.b = static_cast<u64>(cat);
        e.thread = 11;
        e.type = static_cast<u16>(EventType::Wait);
        c.events.push_back(e);
    };
    push_wait(WaitCategory::PipelineBuilding, stall_start + 580'000'000, 540'000'000, 50, 77);
    push_wait(WaitCategory::WaitWorker, stall_start + 595'000'000, 550'000'000, 50, 0);
    Event task{};
    task.t_ns = stall_start + 580'000'000;
    task.frame = 50;
    task.task = 77;
    task.a = stall_start + 20'000'000; // start
    task.b = stall_start + 10'000'000; // submit
    task.c = 400'000ull | (120'000ull << 32);
    task.d = 50;
    task.thread = 12;
    task.type = static_cast<u16>(EventType::Task);
    task.flags = TaskFlagsKind(TaskKind::Pipeline);
    c.events.push_back(task);
    std::sort(c.events.begin(), c.events.end(),
              [](const Event& x, const Event& y) { return x.t_ns < y.t_ns; });
    SystemSample s{};
    s.t_ns = c.start_ns + 1'000'000'000;
    s.proc_cpu_ticks = 100;
    s.rss_kb = 1'000'000;
    s.cpu_freq_khz.fill(-1);
    s.cpu_online.fill(-1);
    s.thermal_status = 0;
    s.battery_temp_c10 = 350;
    s.mem_available_kb = 500'000;
    s.mem_total_kb = 4'000'000;
    s.native_heap_kb = -1;
    s.swap_kb = -1;
    s.psi_memory_some_avg10_x100 = -1;
    s.thermal_zone_max_mc = -1;
    c.samples.push_back(s);
    c.thread_names = {{11, "EmuThread"}, {12, "Pipeline workers"}};
    c.pools_at_stop = {{"Pipeline workers", 3, 3, 5, 5}, {"Shader workers", 2, 2, 0, 0}};
    c.calibration_ns = {30, 2, 5};
    return c;
}
} // namespace

TEST_CASE("PerfDiag: frame statistics are computed from the recorded frames",
          "[common][perfdiag]") {
    const Capture c = MakeSyntheticCapture();
    const Analysis a = Analyze(c);
    REQUIRE(a.frames.count == 100);
    REQUIRE(a.frames.max_ms == Catch::Approx(600.0));
    REQUIRE(a.frames.median_ms == Catch::Approx(30.0));
    REQUIRE(a.frames.over_33 == 1);
    REQUIRE(a.frames.over_500 == 1);
    REQUIRE(a.frames.longest_run_over_33 == 1);
    REQUIRE(Percentile({1, 2, 3, 4, 5}, 50) == Catch::Approx(3.0));
    REQUIRE(Percentile({1, 2, 3, 4, 5}, 100) == Catch::Approx(5.0));
}

TEST_CASE("PerfDiag: a stall caused by a pipeline wait chain is attributed with evidence",
          "[common][perfdiag]") {
    const Capture c = MakeSyntheticCapture();
    const Analysis a = Analyze(c);
    REQUIRE(a.stall_count == 1);
    REQUIRE(a.stalls.size() == 1);
    const auto& s = a.stalls[0];
    REQUIRE(s.frame == 50);
    REQUIRE(s.dominant.find("pipeline wait chain") != std::string::npos);
    REQUIRE(s.level == Finding::Level::Confirmed);
    bool task_listed = false;
    for (const auto& l : s.timeline) {
        task_listed |= l.find("task #77") != std::string::npos;
    }
    REQUIRE(task_listed);
    REQUIRE(a.pools[0].tasks_seen == 1);
    REQUIRE(a.pools[0].queue_avg_ms == Catch::Approx(10.0));
    REQUIRE(a.pools[0].exec_avg_ms == Catch::Approx(560.0));
    REQUIRE(a.pools[0].max_queue_depth == 1);
}

TEST_CASE("PerfDiag: reports are valid text, CSV and JSON", "[common][perfdiag]") {
    const Capture c = MakeSyntheticCapture();
    const Analysis a = Analyze(c);
    const std::string text = RenderTextReport(c, a);
    REQUIRE(text.find("AZAHAR PERFORMANCE REPORT") != std::string::npos);
    REQUIRE(text.find("KNOWN MEASUREMENT LIMITATIONS") != std::string::npos);
    REQUIRE(text.find("CONFIRMED BOTTLENECK") != std::string::npos);

    const std::string csv = RenderEventsCsv(c);
    std::size_t header_cols = 0;
    std::size_t rows = 0;
    std::size_t pos = 0;
    while (pos < csv.size()) {
        const std::size_t nl = csv.find('\n', pos);
        const std::string line = csv.substr(pos, nl - pos);
        if (header_cols == 0) {
            header_cols = CsvColumns(line);
        } else {
            REQUIRE(CsvColumns(line) == header_cols);
            ++rows;
        }
        pos = nl + 1;
    }
    REQUIRE(header_cols == 17);
    REQUIRE(rows >= 100 + 3); // frames + wait/task events + sample

    const std::string json = RenderSummaryJson(c, a);
    REQUIRE(JsonChecker{json}.Valid());
    // Session identity and requested/actual worker counts agree in all three formats.
    const std::string id =
        std::to_string(c.wall_start_epoch_s) + "-" + std::to_string(c.start_ns / 1000000);
    REQUIRE(text.find("session id: " + id) != std::string::npos);
    REQUIRE(csv.find("id=" + id) != std::string::npos);
    REQUIRE(json.find("\"id\": \"" + id + "\"") != std::string::npos);
    REQUIRE(text.find("Pipeline workers requested=3 actual=3") != std::string::npos);
    REQUIRE(csv.find("Pipeline workers requested=3 actual=3") != std::string::npos);
    REQUIRE(json.find("Pipeline workers requested=3 actual=3") != std::string::npos);
    REQUIRE(json.find("\"workers_requested\": 3") != std::string::npos);
    REQUIRE(json.find("\"Test \\\"phone\\\"\"") != std::string::npos); // escaping
    REQUIRE(json.find("line\\nbreak,comma") != std::string::npos);

    // Optionally keep the generated files (used to produce the sample report in the docs).
    if (const char* dir = std::getenv("PERFDIAG_SAMPLE_DIR")) {
        std::ofstream{std::string{dir} + "/Azahar_Performance_Report.txt"} << text;
        std::ofstream{std::string{dir} + "/Azahar_Performance_Events.csv"} << csv;
        std::ofstream{std::string{dir} + "/Azahar_Performance_Summary.json"} << json;
    }

    // An empty capture still yields valid output.
    Capture empty;
    const Analysis ea = Analyze(empty);
    REQUIRE(JsonChecker{RenderSummaryJson(empty, ea)}.Valid());
    REQUIRE_FALSE(RenderTextReport(empty, ea).empty());
}

TEST_CASE("PerfDiag: buffers are released after a recording and a second one works",
          "[common][perfdiag]") {
    for (int round = 0; round < 2; ++round) {
        const Capture c = Record([] {
            RecordWait(WaitCategory::WaitWorker, CurrentFrame(), 0, 3'000'000);
            OnFrameBoundary();
        });
        REQUIRE(c.events.size() == 1);
        REQUIRE(c.frames.size() == 1);
        REQUIRE_FALSE(Recording());
    }
    // After Stop, producers are inert and cannot touch the released buffers.
    RecordWait(WaitCategory::WaitWorker, 1, 0, 3'000'000);
    OnFrameBoundary();
}
