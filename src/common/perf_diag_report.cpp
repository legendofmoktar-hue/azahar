// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <unordered_map>

#include <fmt/format.h>

#include "common/perf_diag.h"

namespace PerfDiag {

namespace {

constexpr double NS_PER_MS = 1e6;

double Ms(u64 ns) {
    return static_cast<double>(ns) / NS_PER_MS;
}

double Us(u32 us) {
    return static_cast<double>(us) / 1000.0;
}

std::string ThreadLabel(const Capture& c, u32 tid) {
    for (const auto& [id, name] : c.thread_names) {
        if (id == tid) {
            return fmt::format("{}({})", name, tid);
        }
    }
    return fmt::format("tid {}", tid);
}

struct TaskView {
    u64 task, origin_frame, completion_frame;
    u64 submit_ns, start_ns, end_ns;
    double shader_wait_ms, create_ms;
    bool shader_pool, startup, failed;
    TaskKind kind;
    u32 thread;
};

TaskView ToTask(const Event& e) {
    TaskView t{};
    t.task = e.task;
    t.origin_frame = e.frame;
    t.completion_frame = e.d;
    t.submit_ns = e.b;
    t.start_ns = e.a;
    t.end_ns = e.t_ns;
    t.shader_wait_ms = static_cast<double>(e.c & 0xFFFFFFFFull) / 1000.0;
    t.create_ms = static_cast<double>(e.c >> 32) / 1000.0;
    t.shader_pool = (e.flags & TASK_FLAG_SHADER_POOL) != 0;
    t.startup = (e.flags & TASK_FLAG_STARTUP) != 0;
    t.failed = (e.flags & TASK_FLAG_FAILED) != 0;
    t.kind = TaskFlagsGetKind(e.flags);
    t.thread = e.thread;
    return t;
}

std::string Rel(const Capture& c, u64 ns) {
    return fmt::format("+{:.3f}s", ns >= c.start_ns ? Ms(ns - c.start_ns) / 1000.0
                                                    : -Ms(c.start_ns - ns) / 1000.0);
}

std::string CsvEscape(const std::string& s) {
    if (s.find_first_of(",\"\n\r") == std::string::npos) {
        return s;
    }
    std::string out = "\"";
    for (const char ch : s) {
        if (ch == '"') {
            out += '"';
        }
        out += ch;
    }
    out += '"';
    return out;
}

std::string JsonEscape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 2);
    for (const unsigned char ch : s) {
        switch (ch) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (ch < 0x20) {
                out += fmt::format("\\u{:04x}", ch);
            } else {
                out += static_cast<char>(ch);
            }
        }
    }
    return out;
}

std::string JStr(const std::string& s) {
    return "\"" + JsonEscape(s) + "\"";
}

/// JSON number that stays valid for NaN/inf.
std::string JNum(double v) {
    if (!std::isfinite(v)) {
        return "null";
    }
    return fmt::format("{:.4f}", v);
}

std::string Pct(double v) {
    return v < 0 ? std::string{"unavailable"} : fmt::format("{:.1f}%", v);
}

std::string KbToMb(s64 kb) {
    return kb < 0 ? std::string{"unavailable"}
                  : fmt::format("{:.0f} MB", static_cast<double>(kb) / 1024.0);
}

constexpr double USER_HZ_TICKS = 100.0; // Android/Linux USER_HZ

} // namespace

const char* LevelName(Finding::Level l) noexcept {
    switch (l) {
    case Finding::Level::Confirmed:
        return "CONFIRMED BOTTLENECK";
    case Finding::Level::StronglySuspected:
        return "STRONGLY SUSPECTED";
    case Finding::Level::Possible:
        return "POSSIBLE CONTRIBUTOR";
    default:
        return "INSUFFICIENT EVIDENCE";
    }
}

double Percentile(std::vector<double> v, double p) {
    if (v.empty()) {
        return 0.0;
    }
    std::sort(v.begin(), v.end());
    if (v.size() == 1) {
        return v[0];
    }
    const double rank = p / 100.0 * static_cast<double>(v.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(rank));
    const std::size_t hi = static_cast<std::size_t>(std::ceil(rank));
    return v[lo] + (v[hi] - v[lo]) * (rank - static_cast<double>(lo));
}

namespace {

FrameStats ComputeFrameStats(const Capture& c) {
    FrameStats s;
    s.count = c.frames.size();
    if (c.frames.empty()) {
        return s;
    }
    std::vector<double> ms;
    ms.reserve(c.frames.size());
    double sum = 0;
    u64 run = 0;
    double run_ms = 0;
    for (std::size_t i = 0; i < c.frames.size(); ++i) {
        const auto& f = c.frames[i];
        const double d = Ms(f.end_ns - f.start_ns);
        ms.push_back(d);
        sum += d;
        s.max_ms = std::max(s.max_ms, d);
        s.over_33 += d > 33.34;
        s.over_50 += d > 50.0;
        s.over_100 += d > 100.0;
        s.over_500 += d > 500.0;
        if (d > 33.34) {
            s.total_over_33_ms += d - 33.34;
            ++run;
            run_ms += d;
            if (run > s.longest_run_over_33 ||
                (run == s.longest_run_over_33 && run_ms > s.longest_run_total_ms)) {
                s.longest_run_over_33 = run;
                s.longest_run_total_ms = run_ms;
                s.longest_run_start_frame = c.frames[i + 1 - run].id;
            }
        } else {
            run = 0;
            run_ms = 0;
        }
    }
    s.avg_ms = sum / static_cast<double>(ms.size());
    double var = 0;
    for (const double d : ms) {
        var += (d - s.avg_ms) * (d - s.avg_ms);
    }
    s.stddev_ms = std::sqrt(var / static_cast<double>(ms.size()));
    s.median_ms = Percentile(ms, 50);
    s.p90_ms = Percentile(ms, 90);
    s.p95_ms = Percentile(ms, 95);
    s.p99_ms = Percentile(ms, 99);
    return s;
}

struct Sweep {
    u64 max_queue = 0;
    u64 max_running = 0;
};

PoolReport ComputePool(const Capture& c, bool shader_pool, const std::vector<TaskView>& tasks,
                       const std::string& name) {
    PoolReport r;
    r.name = name;
    for (const auto& p : c.pools_at_stop) {
        if (p.name.find(shader_pool ? "Shader" : "Pipeline") != std::string::npos) {
            r.workers = p.actual;
            r.requested = p.requested;
        }
    }
    std::vector<double> queue_ms, exec_ms;
    // Sweep: +1 queued at submit, queued->running at start, -1 running at end.
    struct Point {
        u64 t;
        int dq;
        int dr;
    };
    std::vector<Point> pts;
    double busy_ns = 0;
    for (const auto& t : tasks) {
        if (t.shader_pool != shader_pool) {
            continue;
        }
        ++r.tasks_seen;
        r.failed += t.failed;
        (t.startup ? r.startup_tasks : r.gameplay_tasks) += 1;
        r.cross_frame_tasks += t.origin_frame != t.completion_frame;
        const u64 queue = t.start_ns > t.submit_ns ? t.start_ns - t.submit_ns : 0;
        const u64 exec = t.end_ns > t.start_ns ? t.end_ns - t.start_ns : 0;
        queue_ms.push_back(Ms(queue));
        exec_ms.push_back(Ms(exec));
        r.shader_wait_total_ms += t.shader_wait_ms;
        r.create_total_ms += t.create_ms;
        pts.push_back({t.submit_ns, +1, 0});
        pts.push_back({t.start_ns, -1, +1});
        pts.push_back({t.end_ns, 0, -1});
        const u64 lo = std::max(t.start_ns, c.start_ns);
        const u64 hi = std::min(t.end_ns, c.stop_ns);
        if (hi > lo) {
            busy_ns += static_cast<double>(hi - lo);
        }
    }
    std::sort(pts.begin(), pts.end(), [](const Point& a, const Point& b) {
        if (a.t != b.t) {
            return a.t < b.t;
        }
        // At equal times process submits and starts before finishes.
        return a.dq + a.dr > b.dq + b.dr;
    });
    s64 queued = 0, running = 0;
    for (const auto& p : pts) {
        queued += p.dq;
        running += p.dr;
        r.max_queue_depth =
            std::max<u64>(r.max_queue_depth, static_cast<u64>(std::max<s64>(queued, 0)));
        r.max_running = std::max<u64>(r.max_running, static_cast<u64>(std::max<s64>(running, 0)));
    }
    auto avg = [](const std::vector<double>& v) {
        double s = 0;
        for (const double x : v) {
            s += x;
        }
        return v.empty() ? 0.0 : s / static_cast<double>(v.size());
    };
    r.queue_avg_ms = avg(queue_ms);
    r.queue_p95_ms = Percentile(queue_ms, 95);
    r.queue_max_ms = queue_ms.empty() ? 0.0 : *std::max_element(queue_ms.begin(), queue_ms.end());
    r.exec_avg_ms = avg(exec_ms);
    r.exec_p95_ms = Percentile(exec_ms, 95);
    r.exec_max_ms = exec_ms.empty() ? 0.0 : *std::max_element(exec_ms.begin(), exec_ms.end());
    r.busy_ms = busy_ns / NS_PER_MS;
    const double dur_ms = Ms(c.stop_ns - c.start_ns);
    if (r.workers > 0 && dur_ms > 0) {
        r.utilization = r.busy_ms / (dur_ms * r.workers);
        r.idle_ms = std::max(0.0, dur_ms * r.workers - r.busy_ms);
    }
    return r;
}

double OverlapMs(u64 a0, u64 a1, u64 b0, u64 b1) {
    const u64 lo = std::max(a0, b0);
    const u64 hi = std::min(a1, b1);
    return hi > lo ? Ms(hi - lo) : 0.0;
}

} // namespace

Analysis Analyze(const Capture& c) {
    Analysis a;
    a.duration_s = Ms(c.stop_ns - c.start_ns) / 1000.0;
    a.frames = ComputeFrameStats(c);

    std::vector<TaskView> tasks;
    std::vector<const Event*> waits;
    for (const auto& e : c.events) {
        if (e.type == static_cast<u16>(EventType::Task)) {
            tasks.push_back(ToTask(e));
        } else if (e.type == static_cast<u16>(EventType::Wait)) {
            waits.push_back(&e);
            if (e.b < static_cast<u64>(WaitCategory::Count)) {
                a.wait_total_ms[e.b] += Ms(e.a);
                a.wait_events[e.b] += 1;
            }
        }
    }
    a.pools[0] = ComputePool(c, false, tasks, "Pipeline workers");
    a.pools[1] = ComputePool(c, true, tasks, "Shader workers");

    // Per-metric totals and typical (median) per-frame values.
    std::array<std::vector<double>, METRIC_COUNT> per_metric;
    for (const auto& f : c.frames) {
        for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
            a.metric_total_ms[i] += Us(f.metric_us[i]);
            a.metric_total_count[i] += f.metric_count[i];
            per_metric[i].push_back(Us(f.metric_us[i]));
        }
    }
    std::array<double, METRIC_COUNT> typical{};
    for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
        typical[i] = Percentile(per_metric[i], 50);
    }

    // ---- system samples ----
    {
        double cpu_sum = 0;
        int cpu_n = 0;
        std::unordered_map<u32, double> thread_ticks;
        double thread_span_s = 0;
        for (std::size_t i = 0; i < c.samples.size(); ++i) {
            const auto& s = c.samples[i];
            if (a.rss_start_kb < 0 && s.rss_kb >= 0) {
                a.rss_start_kb = s.rss_kb;
            }
            a.rss_max_kb = std::max(a.rss_max_kb, s.rss_kb);
            a.native_heap_max_kb = std::max(a.native_heap_max_kb, s.native_heap_kb);
            if (s.mem_available_kb >= 0 &&
                (a.mem_available_min_kb < 0 || s.mem_available_kb < a.mem_available_min_kb)) {
                a.mem_available_min_kb = s.mem_available_kb;
            }
            a.thermal_status_max = std::max(a.thermal_status_max, s.thermal_status);
            a.battery_temp_max_c10 = std::max(a.battery_temp_max_c10, s.battery_temp_c10);
            a.thermal_zone_max_mc = std::max(a.thermal_zone_max_mc, s.thermal_zone_max_mc);
            if (s.psi_memory_some_avg10_x100 >= 0) {
                a.psi_available = true;
                a.psi_max_x100 = std::max(a.psi_max_x100, s.psi_memory_some_avg10_x100);
            }
            for (const s32 f : s.cpu_freq_khz) {
                if (f > 0) {
                    a.freq_available = true;
                    a.cpu_freq_max_khz = std::max<s64>(a.cpu_freq_max_khz, f);
                    a.cpu_freq_min_khz =
                        a.cpu_freq_min_khz < 0 ? f : std::min<s64>(a.cpu_freq_min_khz, f);
                }
            }
            if (i > 0 && s.proc_cpu_ticks >= 0 && c.samples[i - 1].proc_cpu_ticks >= 0) {
                const double dt = Ms(s.t_ns - c.samples[i - 1].t_ns) / 1000.0;
                if (dt > 0) {
                    const double pct =
                        static_cast<double>(s.proc_cpu_ticks - c.samples[i - 1].proc_cpu_ticks) /
                        USER_HZ_TICKS / dt * 100.0;
                    cpu_sum += pct;
                    ++cpu_n;
                    a.proc_cpu_max_percent = std::max(a.proc_cpu_max_percent, pct);
                }
            }
            for (const auto& t : s.threads) {
                thread_ticks[t.tid] += t.delta_ticks;
            }
        }
        if (cpu_n > 0) {
            a.proc_cpu_avg_percent = cpu_sum / cpu_n;
        }
        if (c.samples.size() > 1) {
            thread_span_s = Ms(c.samples.back().t_ns - c.samples.front().t_ns) / 1000.0;
        }
        if (thread_span_s > 0) {
            std::map<std::string, double> by_name;
            for (const auto& [tid, ticks] : thread_ticks) {
                std::string name = "tid " + std::to_string(tid);
                for (const auto& [id, n] : c.thread_names) {
                    if (id == tid) {
                        name = n;
                    }
                }
                by_name[name] += ticks / USER_HZ_TICKS / thread_span_s * 100.0;
            }
            for (const auto& kv : by_name) {
                a.top_threads.push_back(kv);
            }
            std::sort(a.top_threads.begin(), a.top_threads.end(),
                      [](const auto& x, const auto& y) { return x.second > y.second; });
            if (a.top_threads.size() > 12) {
                a.top_threads.resize(12);
            }
        }
    }

    // ---- stalls ----
    struct Candidate {
        std::size_t index;
        double duration;
    };
    std::vector<Candidate> stall_frames;
    for (std::size_t i = 0; i < c.frames.size(); ++i) {
        const double d = Ms(c.frames[i].end_ns - c.frames[i].start_ns);
        if (d >= STALL_THRESHOLD_MS) {
            stall_frames.push_back({i, d});
        }
    }
    a.stall_count = stall_frames.size();
    std::sort(stall_frames.begin(), stall_frames.end(),
              [](const Candidate& x, const Candidate& y) { return x.duration > y.duration; });

    std::map<std::string, std::pair<u64, double>> dominant_totals; // label -> (count, ms)
    double all_stall_ms = 0;
    u64 stalls_during_backlog = 0;
    auto classify = [&](const FrameRecord& f, StallReport& r, bool detailed) {
        const double dur = r.duration_ms;
        // Self-time contributions above what a typical frame has.
        std::array<double, METRIC_COUNT> excess{};
        double accounted = 0;
        for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
            const double v = Us(f.metric_us[i]);
            accounted += v;
            excess[i] = std::max(0.0, v - typical[i]);
        }
        r.unaccounted_ms = std::max(0.0, dur - accounted);
        // Pipeline chain: time the scheduler worker spent waiting for pipeline tasks that overlaps
        // this frame.
        double chain_queued = 0, chain_building = 0, chain_cache = 0, chain_unknown = 0;
        for (const Event* w : waits) {
            const u64 dur_ns = w->a;
            const u64 begin = w->t_ns > dur_ns ? w->t_ns - dur_ns : 0;
            const double ov = OverlapMs(begin, w->t_ns, f.start_ns, f.end_ns);
            if (w->b == static_cast<u64>(WaitCategory::PipelineQueued)) {
                chain_queued += ov;
            } else if (w->b == static_cast<u64>(WaitCategory::PipelineBuilding)) {
                chain_building += ov;
            } else if (w->b == static_cast<u64>(WaitCategory::PipelineCacheLoad)) {
                chain_cache += ov;
            } else if (w->b == static_cast<u64>(WaitCategory::PipelineUnknown)) {
                chain_unknown += ov;
            }
        }
        const double chain = chain_queued + chain_building + chain_cache + chain_unknown;
        const double wait_worker = excess[static_cast<std::size_t>(Metric::WaitWorker)];
        std::string label;
        double ms = 0;
        if (wait_worker > 0 &&
            chain >= 0.7 * Us(f.metric_us[static_cast<std::size_t>(Metric::WaitWorker)]) &&
            wait_worker >= excess[static_cast<std::size_t>(Metric::WaitGpuPrevFrame)]) {
            ms = wait_worker;
            const char* split = chain_cache > std::max(chain_queued, chain_building)
                                    ? "startup-cache pipelines"
                                    : (chain_queued > chain_building ? "worker queue backlog"
                                                                     : "pipeline compilation");
            label = fmt::format(
                "pipeline wait chain ({}): emu thread waited {:.0f} ms for the scheduler "
                "worker, which waited {:.0f} ms for pipeline tasks (queued {:.0f}, building "
                "{:.0f}, cache-load {:.0f})",
                split, wait_worker, chain, chain_queued, chain_building, chain_cache);
        } else {
            std::size_t best = 0;
            for (std::size_t i = 1; i < METRIC_COUNT; ++i) {
                if (excess[i] > excess[best]) {
                    best = i;
                }
            }
            ms = excess[best];
            if (ms > 0) {
                label = MetricName(static_cast<Metric>(best));
                if (static_cast<Metric>(best) == Metric::JitRun) {
                    label = "emulated CPU work inside Run() (guest code, JIT compilation, HLE/SVC "
                            "handlers; not separable here)";
                }
            }
        }
        r.dominant = label.empty() ? "none above the typical frame" : label;
        r.dominant_ms = ms;
        const double share = dur > 0 ? ms / dur : 0;
        if (share >= 0.5) {
            r.level = Finding::Level::Confirmed;
        } else if (share >= 0.25) {
            r.level = Finding::Level::StronglySuspected;
        } else if (share >= 0.10) {
            r.level = Finding::Level::Possible;
        } else {
            r.level = Finding::Level::InsufficientEvidence;
            r.dominant += " (explains less than 10% of the frame)";
        }
        if (!detailed) {
            return;
        }
        r.timeline.push_back(
            fmt::format("{} frame {} started, duration {:.1f} ms", Rel(c, f.start_ns), f.id, dur));
        std::string metrics;
        for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
            if (f.metric_us[i] >= 500) {
                metrics += fmt::format("{}={:.1f} ms (x{}, typical {:.1f}); ",
                                       MetricName(static_cast<Metric>(i)), Us(f.metric_us[i]),
                                       f.metric_count[i], typical[i]);
            }
        }
        r.timeline.push_back("  emulation-thread self time: " +
                             (metrics.empty() ? std::string{"nothing above 0.5 ms"} : metrics) +
                             fmt::format("unmeasured={:.1f} ms", r.unaccounted_ms));
        if (f.jit_insns > 0) {
            r.timeline.push_back(fmt::format(
                "  JIT translator: {} guest instructions translated this frame", f.jit_insns));
        }
        struct Line {
            u64 t;
            std::string text;
        };
        std::vector<Line> lines;
        for (const Event* w : waits) {
            const u64 begin = w->t_ns > w->a ? w->t_ns - w->a : 0;
            if (begin >= f.end_ns || w->t_ns <= f.start_ns) {
                continue;
            }
            lines.push_back(
                {begin,
                 fmt::format("{} [{}] {} {:.1f} ms (frame {}){}", Rel(c, begin),
                             ThreadLabel(c, w->thread), EventCodeName(w->b), Ms(w->a), w->frame,
                             w->task ? fmt::format(" task #{}", w->task) : std::string{})});
        }
        std::vector<const TaskView*> overlapping;
        for (const auto& t : tasks) {
            if (t.end_ns > f.start_ns && t.submit_ns < f.end_ns) {
                overlapping.push_back(&t);
            }
        }
        std::sort(overlapping.begin(), overlapping.end(), [](const TaskView* x, const TaskView* y) {
            return (x->end_ns - x->start_ns) > (y->end_ns - y->start_ns);
        });
        const std::size_t shown = std::min<std::size_t>(overlapping.size(), 10);
        for (std::size_t i = 0; i < shown; ++i) {
            const TaskView& t = *overlapping[i];
            lines.push_back(
                {t.start_ns,
                 fmt::format(
                     "{} [{}] task #{} {} {} {}: queued {:.1f} ms, ran {:.1f} ms "
                     "(shader-wait {:.1f}, create {:.1f}), origin frame {}, finished in frame {}{}",
                     Rel(c, t.start_ns), ThreadLabel(c, t.thread), t.task,
                     t.shader_pool ? "shader" : "pipeline", TaskKindName(t.kind),
                     t.startup ? "(startup)" : "(gameplay)", Ms(t.start_ns - t.submit_ns),
                     Ms(t.end_ns - t.start_ns), t.shader_wait_ms, t.create_ms, t.origin_frame,
                     t.completion_frame, t.failed ? " FAILED" : "")});
        }
        if (overlapping.size() > shown) {
            lines.push_back(
                {f.end_ns, fmt::format("  ... {} more worker tasks overlapped this frame",
                                       overlapping.size() - shown)});
        }
        std::sort(lines.begin(), lines.end(),
                  [](const Line& x, const Line& y) { return x.t < y.t; });
        for (auto& l : lines) {
            r.timeline.push_back("  " + l.text);
        }
        // Nearest system sample.
        const SystemSample* best = nullptr;
        for (const auto& s : c.samples) {
            if (!best ||
                (s.t_ns > f.start_ns ? s.t_ns - f.start_ns : f.start_ns - s.t_ns) <
                    (best->t_ns > f.start_ns ? best->t_ns - f.start_ns : f.start_ns - best->t_ns)) {
                best = &s;
            }
        }
        if (best) {
            std::string freqs;
            for (const s32 fq : best->cpu_freq_khz) {
                freqs += fq > 0 ? fmt::format("{} ", fq / 1000) : std::string{"? "};
            }
            r.timeline.push_back(fmt::format(
                "  nearest system sample ({}): rss={} mem_available={} thermal_status={} "
                "cpu_mhz=[{}]",
                Rel(c, best->t_ns), KbToMb(best->rss_kb), KbToMb(best->mem_available_kb),
                best->thermal_status >= 0 ? std::to_string(best->thermal_status) : "unavailable",
                freqs));
        }
    };

    for (std::size_t n = 0; n < stall_frames.size(); ++n) {
        const FrameRecord& f = c.frames[stall_frames[n].index];
        StallReport r;
        r.frame = f.id;
        r.duration_ms = stall_frames[n].duration;
        r.start_s = Ms(f.start_ns - c.start_ns) / 1000.0;
        classify(f, r, n < MAX_STALL_REPORTS);
        all_stall_ms += r.duration_ms;
        auto& slot = dominant_totals[r.level == Finding::Level::InsufficientEvidence
                                         ? std::string{"no measured contributor"}
                                         : r.dominant];
        slot.first += 1;
        slot.second += r.duration_ms;
        if (c.startup_drained_ns == 0 || f.start_ns < c.startup_drained_ns) {
            stalls_during_backlog += c.startup_drained_ns != 0 || c.load_end_ns != 0;
        }
        if (n < MAX_STALL_REPORTS) {
            a.stalls.push_back(std::move(r));
        }
    }

    // ---- findings ----
    auto add = [&](Finding::Level l, std::string title, std::string evidence) {
        a.findings.push_back({l, std::move(title), std::move(evidence)});
    };
    if (a.frames.count == 0) {
        add(Finding::Level::InsufficientEvidence, "No frames recorded",
            "No frame boundary was observed while recording. Keep the game running during the "
            "recording.");
        return a;
    }
    if (a.stall_count == 0) {
        add(Finding::Level::InsufficientEvidence, "No stalls of 100 ms or more were recorded",
            fmt::format("{} frames, longest {:.1f} ms. Nothing to attribute for stalls; see the "
                        "frame-time percentiles for smaller hitches.",
                        a.frames.count, a.frames.max_ms));
    }
    for (const auto& [label, v] : dominant_totals) {
        const double share = all_stall_ms > 0 ? v.second / all_stall_ms : 0;
        Finding::Level lvl = Finding::Level::InsufficientEvidence;
        if (label != "no measured contributor") {
            lvl = share >= 0.5 ? Finding::Level::StronglySuspected
                               : (share >= 0.2 ? Finding::Level::Possible
                                               : Finding::Level::InsufficientEvidence);
            // Upgrade to Confirmed when every stall of this label had the contributor covering the
            // majority of its frame.
            bool all_confirmed = true;
            for (const auto& s : a.stalls) {
                if (s.dominant == label && s.level != Finding::Level::Confirmed) {
                    all_confirmed = false;
                }
            }
            if (all_confirmed && share >= 0.5 && a.stall_count <= MAX_STALL_REPORTS) {
                lvl = Finding::Level::Confirmed;
            }
        }
        add(lvl, fmt::format("Stalls dominated by: {}", label),
            fmt::format("{} of {} stall frames (>= {:.0f} ms), {:.0f} ms of {:.0f} ms stall time "
                        "({:.0f}%). Attribution uses time measured on the emulation thread above a "
                        "typical frame.",
                        v.first, a.stall_count, STALL_THRESHOLD_MS, v.second, all_stall_ms,
                        share * 100.0));
    }
    for (const auto& p : a.pools) {
        if (p.tasks_seen == 0) {
            continue;
        }
        if (p.utilization >= 0.85 && p.queue_avg_ms >= 5.0) {
            add(Finding::Level::StronglySuspected, fmt::format("{} saturated", p.name),
                fmt::format("utilization {:.0f}% of {} workers with average queue wait {:.1f} ms "
                            "(p95 {:.1f} ms, max {:.1f} ms): tasks wait for a free worker.",
                            p.utilization * 100.0, p.workers, p.queue_avg_ms, p.queue_p95_ms,
                            p.queue_max_ms));
        } else if (p.queue_p95_ms >= 50.0) {
            add(Finding::Level::Possible, fmt::format("{} queue waits", p.name),
                fmt::format("p95 queue wait {:.1f} ms, max {:.1f} ms, utilization {:.0f}%.",
                            p.queue_p95_ms, p.queue_max_ms, p.utilization * 100.0));
        }
        if (p.failed > 0) {
            add(Finding::Level::Confirmed, fmt::format("{} failures", p.name),
                fmt::format("{} tasks reported failure.", p.failed));
        }
    }
    const auto st = [&](StartupCounter s) { return c.startup[static_cast<std::size_t>(s)]; };
    if (c.load_end_ns != 0 && st(StartupCounter::StartupPipelineTasksQueued) > 0) {
        const bool drained = c.startup_drained_ns != 0;
        const double after_load_ms = drained && c.startup_drained_ns > c.load_end_ns
                                         ? Ms(c.startup_drained_ns - c.load_end_ns)
                                         : 0;
        if (!drained || after_load_ms > 1000.0) {
            add(Finding::Level::Possible, "Startup pipeline backlog still draining after load",
                fmt::format("{} of {} cache-load pipeline tasks had completed at the end of the "
                            "report; the backlog {} ({:.0f} ms after the loader returned). Stalls "
                            "recorded before it drained: {}.",
                            st(StartupCounter::StartupPipelineTasksDone),
                            st(StartupCounter::StartupPipelineTasksQueued),
                            drained ? "drained" : "had not drained", after_load_ms,
                            stalls_during_backlog));
        }
    }
    {
        const double probe = a.metric_total_ms[static_cast<std::size_t>(Metric::SyncPipelineProbe)];
        if (probe >= 200.0) {
            add(Finding::Level::StronglySuspected,
                "Pipelines created synchronously on the emulation thread",
                fmt::format(
                    "{:.0f} ms in {} driver-cache probes on the emulation thread.", probe,
                    a.metric_total_count[static_cast<std::size_t>(Metric::SyncPipelineProbe)]));
        }
    }
    // Memory and thermal observations are reported as contributors only when the measured value
    // crosses a clear threshold; they cannot be tied to individual frames without more data.
    if (a.mem_available_min_kb >= 0 && !c.samples.empty()) {
        s64 total = -1;
        for (const auto& smp : c.samples) {
            total = std::max(total, smp.mem_total_kb);
        }
        if (total > 0 && a.mem_available_min_kb * 100 < total * 8) {
            add(Finding::Level::Possible, "Low available system memory",
                fmt::format(
                    "MemAvailable fell to {} of {} total (below 8%). Low memory can cause "
                    "reclaim stalls; this is a system-level observation, not tied to specific "
                    "frames.",
                    KbToMb(a.mem_available_min_kb), KbToMb(total)));
        }
    }
    if (a.psi_available && a.psi_max_x100 >= 500) {
        add(Finding::Level::Possible, "Memory pressure (PSI)",
            fmt::format("memory 'some' avg10 reached {:.2f}%.",
                        static_cast<double>(a.psi_max_x100) / 100.0));
    }
    if (a.thermal_status_max >= 3) {
        add(Finding::Level::Possible, "Android reported thermal throttling status",
            fmt::format(
                "maximum thermal status {} (0 none, 1 light, 2 moderate, 3 severe, 4 critical).",
                a.thermal_status_max));
    }
    if (a.freq_available && a.cpu_freq_max_khz > 0 && a.cpu_freq_min_khz > 0) {
        // Compare the clocks of the first and last quarter of the session.
        auto avg_freq = [&](std::size_t from, std::size_t to) {
            double sum = 0;
            int n = 0;
            for (std::size_t i = from; i < to && i < c.samples.size(); ++i) {
                for (const s32 f : c.samples[i].cpu_freq_khz) {
                    if (f > 0) {
                        sum += f;
                        ++n;
                    }
                }
            }
            return n ? sum / n : 0.0;
        };
        const std::size_t n = c.samples.size();
        if (n >= 8) {
            const double first = avg_freq(0, n / 4), last = avg_freq(n - n / 4, n);
            if (first > 0 && last < first * 0.8) {
                add(Finding::Level::Possible, "CPU clocks dropped during the session",
                    fmt::format(
                        "mean core clock fell from {:.0f} MHz (first quarter) to {:.0f} MHz "
                        "(last quarter). This can be thermal or governor behavior; the "
                        "cause is not determined by this data.",
                        first / 1000.0, last / 1000.0));
            }
        }
    }
    if (a.stall_count > 0 && a.findings.empty()) {
        add(Finding::Level::InsufficientEvidence, "Stalls without a measured cause",
            "Stall frames were recorded but none of the measured intervals explains them.");
    }
    return a;
}

namespace {

void AppendKv(std::string& out, const std::vector<KeyValue>& kv, const char* indent) {
    for (const auto& [k, v] : kv) {
        out += fmt::format("{}{}: {}\n", indent, k, v);
    }
}

/// Session identity and worker configuration, identical in TXT, CSV and JSON.
std::string SessionId(const Capture& c) {
    return fmt::format("{}-{}", c.wall_start_epoch_s, c.start_ns / 1000000);
}

std::string WorkerConfigText(const Capture& c) {
    std::string o;
    for (const auto& p : c.pools_at_stop) {
        o += fmt::format("{}{} requested={} actual={}", o.empty() ? "" : "; ", p.name, p.requested,
                         p.actual);
    }
    return o.empty() ? "unavailable (no pool registered)" : o;
}
} // namespace

std::string RenderTextReport(const Capture& c, const Analysis& a) {
    std::string o;
    o += "AZAHAR PERFORMANCE REPORT\n=========================\n\n";
    o += "Everything below was measured while the emulator was running a game, except where a "
         "value is\n"
         "marked unavailable. Attribution levels are rule-based (see section 5 and 15), not "
         "proof.\n\n";
    o += "1. DEVICE AND BUILD\n-------------------\n";
    AppendKv(o, c.info.device, "  ");
    o += "\n2. EFFECTIVE RUNTIME SETTINGS (read at the start of the recording)\n";
    o += "-------------------------------------------------------------------\n";
    AppendKv(o, c.info.settings, "  ");
    o += fmt::format(
        "\n3. SESSION\n----------\n  session id: {}\n  recording duration: {:.1f} s\n  frames "
        "recorded: {} (first frame id {})\n  events recorded: {} (dropped: {}), frames dropped: "
        "{}\n  worker configuration: {}\n\n",
        SessionId(c), a.duration_s, c.frames.size(), c.first_frame_id, c.events.size(),
        c.dropped_events, c.dropped_frames, WorkerConfigText(c));
    const auto& f = a.frames;
    o += "4. FRAME TIMES\n--------------\n";
    o += fmt::format(
        "  frames: {}\n  average: {:.2f} ms ({:.1f} FPS)\n  median: {:.2f} ms\n  p90: {:.2f} ms\n"
        "  p95: {:.2f} ms\n  p99: {:.2f} ms\n  max: {:.2f} ms\n  std deviation: {:.2f} ms\n"
        "  frames > 33.3 ms: {}\n  frames > 50 ms: {}\n  frames > 100 ms: {}\n"
        "  frames > 500 ms: {}\n  longest run of consecutive frames > 33.3 ms: {} frames "
        "(starting at frame {}, {:.0f} ms total)\n  time above the 33.3 ms budget: {:.0f} ms\n\n",
        f.count, f.avg_ms, f.avg_ms > 0 ? 1000.0 / f.avg_ms : 0.0, f.median_ms, f.p90_ms, f.p95_ms,
        f.p99_ms, f.max_ms, f.stddev_ms, f.over_33, f.over_50, f.over_100, f.over_500,
        f.longest_run_over_33, f.longest_run_start_frame, f.longest_run_total_ms,
        f.total_over_33_ms);
    o += "   A frame is the interval between two consecutive presented frames (SwapBuffers).\n\n";
    o +=
        "5. FINDINGS (evidence levels: confirmed / strongly suspected / possible / insufficient)\n";
    o += "--------------------------------------------------------------------------------------\n";
    if (a.findings.empty()) {
        o += "  none\n";
    }
    int n = 1;
    for (const auto& fd : a.findings) {
        o += fmt::format("  [{}] {}. {}\n      {}\n", LevelName(fd.level), n++, fd.title,
                         fd.evidence);
    }
    o += fmt::format("\n6. LONG STALLS (frames >= {:.0f} ms): {} total, {} shown\n",
                     STALL_THRESHOLD_MS, a.stall_count, a.stalls.size());
    o += "---------------------------------------------------------\n";
    for (const auto& s : a.stalls) {
        o += fmt::format(
            "\n  Frame {} at {:.1f}s, {:.1f} ms\n  Dominant contributor: {}\n  Evidence level: {} "
            "({:.1f} ms measured above a typical frame, {:.1f} ms of the frame not measured)\n",
            s.frame, s.start_s, s.duration_ms, s.dominant, LevelName(s.level), s.dominant_ms,
            s.unaccounted_ms);
        for (const auto& l : s.timeline) {
            o += "    " + l + "\n";
        }
    }
    o += "\n7. EMULATION THREAD TIME BY CATEGORY (self time, summed over all recorded frames)\n";
    o += "-------------------------------------------------------------------------------\n";
    for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
        o += fmt::format("  {:<24} {:>10.1f} ms  in {} intervals\n",
                         MetricName(static_cast<Metric>(i)), a.metric_total_ms[i],
                         a.metric_total_count[i]);
    }
    o += "  Note: 'jit_run' is the whole Run() call minus the timed intervals nested in it. It "
         "includes\n"
         "  guest code execution, JIT compilation and HLE/SVC handlers, and cannot be split "
         "further.\n";
    o += "\n  Waits of at least 1 ms (events):\n";
    for (std::size_t i = 0; i < a.wait_total_ms.size(); ++i) {
        if (a.wait_events[i]) {
            o += fmt::format("    {:<44} {:>9.1f} ms in {} waits\n",
                             WaitCategoryName(static_cast<WaitCategory>(i)), a.wait_total_ms[i],
                             a.wait_events[i]);
        }
    }
    o += "\n8. WORKER POOLS (from tasks that finished during the recording)\n";
    o += "----------------------------------------------------------------\n";
    for (const auto& p : a.pools) {
        o += fmt::format(
            "  {} (requested {} / actual {} worker threads)\n    tasks seen: {} (startup {}, "
            "gameplay {}), failed: {}\n"
            "    queue wait avg/p95/max: {:.2f} / {:.2f} / {:.2f} ms\n"
            "    execution avg/p95/max: {:.2f} / {:.2f} / {:.2f} ms\n"
            "    shader-dependency wait inside tasks: {:.1f} ms, pipeline creation: {:.1f} ms\n"
            "    max queue depth (completed tasks only): {}, max running: {}\n"
            "    busy {:.0f} ms, idle {:.0f} ms, utilization {:.0f}%\n"
            "    tasks that finished in a later frame than they originated in: {}\n",
            p.name, p.requested, p.workers, p.tasks_seen, p.startup_tasks, p.gameplay_tasks,
            p.failed, p.queue_avg_ms, p.queue_p95_ms, p.queue_max_ms, p.exec_avg_ms, p.exec_p95_ms,
            p.exec_max_ms, p.shader_wait_total_ms, p.create_total_ms, p.max_queue_depth,
            p.max_running, p.busy_ms, p.idle_ms, p.utilization * 100.0, p.cross_frame_tasks);
    }
    o += "  Pool counters at the start and at the stop of the recording "
         "(scheduled/done, pending = scheduled - done; pool lifetime counters kept by the "
         "worker itself):\n";
    for (const auto& p : c.pools_at_start) {
        o += fmt::format("    start {}: requested {} actual {}: {}/{}\n", p.name, p.requested,
                         p.actual, p.scheduled, p.done);
    }
    for (const auto& p : c.pools_at_stop) {
        o += fmt::format("    stop  {}: requested {} actual {}: {}/{} (pending {})\n", p.name,
                         p.requested, p.actual, p.scheduled, p.done,
                         p.scheduled - std::min(p.scheduled, p.done));
    }
    o += "  Worker contention on the internal queue mutex is not measured (see limitations).\n";
    const auto st = [&](StartupCounter s) { return c.startup[static_cast<std::size_t>(s)]; };
    o += "\n9. PIPELINE CACHE AND STARTUP (counters of this recording only; loading that finished "
         "before the recording started is unavailable, not zero)\n";
    o += "-----------------------------------------------------------------------------------------"
         "\n";
    for (std::size_t i = 0; i < STARTUP_COUNTER_COUNT; ++i) {
        o += fmt::format("  {:<50} {}\n", StartupCounterName(static_cast<StartupCounter>(i)),
                         c.startup[i]);
    }
    if (c.load_begin_ns != 0 && c.load_end_ns >= c.load_begin_ns) {
        o += fmt::format("  cache load (loader thread) duration: {:.0f} ms\n",
                         Ms(c.load_end_ns - c.load_begin_ns));
        if (c.startup_drained_ns != 0) {
            o += fmt::format(
                "  startup pipeline backlog drained {:.0f} ms after the loader returned\n",
                c.startup_drained_ns > c.load_end_ns ? Ms(c.startup_drained_ns - c.load_end_ns)
                                                     : 0.0);
        } else {
            o += fmt::format("  startup pipeline backlog NOT drained when the report was created "
                             "({} of {} done)\n",
                             st(StartupCounter::StartupPipelineTasksDone),
                             st(StartupCounter::StartupPipelineTasksQueued));
        }
    } else {
        o += "  cache load timing: unavailable (no cache load observed in this process)\n";
    }
    o += "  Counters recorded during the recording window:\n";
    for (std::size_t i = 0; i < COUNTER_COUNT; ++i) {
        const auto cc = static_cast<Counter>(i);
        if (cc == Counter::JitRunCalls || cc == Counter::JitTranslatedInsns ||
            cc == Counter::JitTranslationBursts || cc == Counter::JitTranslationSpanNs ||
            cc == Counter::JitInvalidations || cc == Counter::JitClears ||
            cc == Counter::TexUploads || cc == Counter::TexUploadBytes ||
            cc == Counter::TexDecodes || cc == Counter::TexDecodeBytes ||
            cc == Counter::TexAllocs || cc == Counter::TexDownloads) {
            continue;
        }
        o += fmt::format("    {:<46} {}\n", CounterName(cc), c.counters[i]);
    }
    const auto ct = [&](Counter k) { return c.counters[static_cast<std::size_t>(k)]; };
    o += "\n10. JIT (Dynarmic)\n-------------------\n";
    o += fmt::format("  Run() calls: {}\n  guest instructions translated: {}\n  translation bursts "
                     "(heuristic, ~blocks): {}\n"
                     "  summed burst span: {:.1f} ms (front-end translator only, EXCLUDES IR "
                     "optimization and code emission)\n"
                     "  InvalidateCacheRange calls: {}, ClearCache calls: {}, time {:.1f} ms\n",
                     ct(Counter::JitRunCalls), ct(Counter::JitTranslatedInsns),
                     ct(Counter::JitTranslationBursts), Ms(ct(Counter::JitTranslationSpanNs)),
                     ct(Counter::JitInvalidations), ct(Counter::JitClears),
                     a.metric_total_ms[static_cast<std::size_t>(Metric::JitInvalidate)]);
    o += "  Block compilation time, compiled block count, block-cache hits/misses and compile "
         "failures are\n"
         "  NOT available: Dynarmic is an external submodule without hooks for them (see "
         "limitations).\n";
    o += "\n11. TEXTURES AND RESOURCES\n---------------------------\n";
    o += fmt::format(
        "  uploads: {} ({:.1f} MB staged)\n  decodes: {} ({:.1f} MB source)\n  host image "
        "allocations: {}\n  downloads (GPU->CPU): {}\n",
        ct(Counter::TexUploads), static_cast<double>(ct(Counter::TexUploadBytes)) / 1048576.0,
        ct(Counter::TexDecodes), static_cast<double>(ct(Counter::TexDecodeBytes)) / 1048576.0,
        ct(Counter::TexAllocs), ct(Counter::TexDownloads));
    o += "  Texture format conversion is part of decode (the decoder converts while untiling) and "
         "is not\n"
         "  timed separately. Resource-cache hit/miss counts are not instrumented.\n";
    o += "\n12. GPU\n-------\n";
    o += "  See the 'gpu_*' entries in section 2 for what the device supports. GPU execution time "
         "is NOT\n"
         "  measured by this build; only CPU waiting for the GPU is (wait_gpu_prev_frame,\n"
         "  wait_stream_buffer, wait_scheduler_finish, wait_present, "
         "emu_thread_wait_worker_drain).\n";
    o += "\n13. CPU, MEMORY AND THERMAL (sampled once per "
         "second)\n-----------------------------------------------\n";
    o += fmt::format("  process CPU: average {} of one core, peak {}\n",
                     Pct(a.proc_cpu_avg_percent), Pct(a.proc_cpu_max_percent));
    o += fmt::format(
        "  RSS: start {}, peak {}\n  native heap peak: {}\n  system MemAvailable minimum: {}\n",
        KbToMb(a.rss_start_kb), KbToMb(a.rss_max_kb), KbToMb(a.native_heap_max_kb),
        KbToMb(a.mem_available_min_kb));
    o += fmt::format("  memory pressure (PSI): {}\n",
                     a.psi_available
                         ? fmt::format("max {:.2f}%", static_cast<double>(a.psi_max_x100) / 100.0)
                         : std::string{"unavailable (not readable by apps on this device)"});
    o += fmt::format(
        "  Android thermal status max: {}\n  battery temperature max: {}\n  hottest readable "
        "thermal zone: {}\n",
        a.thermal_status_max >= 0 ? std::to_string(a.thermal_status_max)
                                  : std::string{"unavailable"},
        a.battery_temp_max_c10 >= 0 ? fmt::format("{:.1f} C", a.battery_temp_max_c10 / 10.0)
                                    : std::string{"unavailable"},
        a.thermal_zone_max_mc >= 0 ? fmt::format("{:.1f} C", a.thermal_zone_max_mc / 1000.0)
                                   : std::string{"unavailable (not readable by apps)"});
    o += fmt::format("  CPU frequencies: {}\n",
                     a.freq_available
                         ? fmt::format("{:.0f}-{:.0f} MHz observed", a.cpu_freq_min_khz / 1000.0,
                                       a.cpu_freq_max_khz / 1000.0)
                         : std::string{"unavailable (cpufreq sysfs not readable by apps)"});
    if (!a.top_threads.empty()) {
        o += "  busiest threads (average CPU of one core over the session):\n";
        for (const auto& [name, pct] : a.top_threads) {
            o += fmt::format("    {:<24} {:.1f}%\n", name, pct);
        }
    } else {
        o += "  per-thread CPU: unavailable\n";
    }
    o += "\n14. DIAGNOSTIC OVERHEAD (estimate)\n----------------------------------\n";
    o += fmt::format(
        "  measured costs: clock read {} ns, counter add {} ns, event write {} ns\n"
        "  estimated instrumentation time during the recording: {:.1f} ms across all threads "
        "({:.3f}% of the recording wall time on one core)\n"
        "  This is calculated from call counts times measured unit costs, not measured by "
        "comparing against an uninstrumented run.\n",
        c.calibration_ns[0], c.calibration_ns[1], c.calibration_ns[2], Ms(c.overhead_estimate_ns),
        a.duration_s > 0 ? Ms(c.overhead_estimate_ns) / (a.duration_s * 1000.0) * 100.0 : 0.0);
    o += "\n15. KNOWN MEASUREMENT LIMITATIONS\n---------------------------------\n";
    o +=
        "  - GPU execution time is not measured (no GPU timestamp queries are issued).\n"
        "  - JIT block compile time/count/cache hit rate need Dynarmic changes; only "
        "translator-call\n"
        "    counts (a proxy for compiled code volume) and Run() self time are available.\n"
        "  - 'jit_run' includes HLE/SVC handling executed inside Run().\n"
        "  - Worker queue-mutex contention is not measured; queue wait and shader-dependency wait "
        "are.\n"
        "  - Max queue depth is derived from tasks that finished during the recording.\n"
        "  - Wait events are only stored for waits of 1 ms or more; shorter waits are in the "
        "totals.\n"
        "  - CPU frequency, thermal zones, PSI and per-core online state may be blocked by Android "
        "for\n"
        "    apps; they are shown as unavailable when so.\n"
        "  - Attribution to a dominant contributor compares each stall frame against the median "
        "frame\n"
        "    and only considers intervals measured on the emulation thread and the worker tasks.\n";
    if (c.dropped_events > 0 || c.dropped_frames > 0) {
        o += fmt::format("  - WARNING: {} events and {} frames were dropped because the bounded "
                         "buffers filled up.\n",
                         c.dropped_events, c.dropped_frames);
    }
    return o;
}

std::string RenderEventsCsv(const Capture& c) {
    std::string o =
        "type,t_s,frame,task_id,thread_id,thread_name,category,duration_ms,queue_ms,exec_ms,"
        "shader_wait_ms,create_ms,completion_frame,pool,phase,status,detail\n";
    o +=
        fmt::format("session,0,,,,,,{:.3f},,,,,,,,,id={};frames={};workers={}\n",
                    Ms(c.stop_ns - c.start_ns), SessionId(c), c.frames.size(), WorkerConfigText(c));
    struct Row {
        u64 t;
        std::string text;
    };
    std::vector<Row> rows;
    auto tname = [&](u32 tid) {
        for (const auto& [id, name] : c.thread_names) {
            if (id == tid) {
                return name;
            }
        }
        return std::string{};
    };
    auto ts = [&](u64 ns) { return Ms(ns >= c.start_ns ? ns - c.start_ns : 0) / 1000.0; };
    for (const auto& f : c.frames) {
        std::string detail;
        for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
            if (f.metric_us[i]) {
                detail += fmt::format("{}={:.3f}ms;", MetricName(static_cast<Metric>(i)),
                                      Us(f.metric_us[i]));
            }
        }
        detail += fmt::format("jit_insns={};tex_uploads={}", f.jit_insns, f.tex_uploads);
        rows.push_back(
            {f.end_ns, fmt::format("FRAME,{:.6f},{},,,,,{:.3f},,,,,,,,,{}\n", ts(f.end_ns), f.id,
                                   Ms(f.end_ns - f.start_ns), CsvEscape(detail))});
    }
    for (const auto& e : c.events) {
        if (e.type == static_cast<u16>(EventType::Task)) {
            const TaskView t = ToTask(e);
            rows.push_back(
                {t.end_ns,
                 fmt::format(
                     "TASK,{:.6f},{},{},{},{},{},{:.3f},{:.3f},{:.3f},{:.3f},{:.3f},{},{},{},{},{}"
                     "\n",
                     ts(t.end_ns), t.origin_frame, t.task, t.thread, CsvEscape(tname(t.thread)),
                     TaskKindName(t.kind), Ms(t.end_ns - t.submit_ns), Ms(t.start_ns - t.submit_ns),
                     Ms(t.end_ns - t.start_ns), t.shader_wait_ms, t.create_ms, t.completion_frame,
                     t.shader_pool ? "shader" : "pipeline", t.startup ? "startup" : "gameplay",
                     t.failed ? "failed" : "ok",
                     t.origin_frame != t.completion_frame ? "completed_in_later_frame" : "")});
        } else if (e.type == static_cast<u16>(EventType::Wait)) {
            rows.push_back(
                {e.t_ns, fmt::format("WAIT,{:.6f},{},{},{},{},{},{:.3f},,,,,,,,,\n", ts(e.t_ns),
                                     e.frame, e.task, e.thread, CsvEscape(tname(e.thread)),
                                     EventCodeName(e.b), Ms(e.a))});
        }
    }
    for (std::size_t i = 0; i < c.samples.size(); ++i) {
        const auto& s = c.samples[i];
        std::string detail =
            fmt::format("rss_kb={};swap_kb={};native_heap_kb={};mem_avail_kb={};thermal_status={};"
                        "battery_c10={};zone_mc={};freq_mhz=",
                        s.rss_kb, s.swap_kb, s.native_heap_kb, s.mem_available_kb, s.thermal_status,
                        s.battery_temp_c10, s.thermal_zone_max_mc);
        for (const s32 f : s.cpu_freq_khz) {
            detail += f > 0 ? std::to_string(f / 1000) + "|" : std::string{"?|"};
        }
        double cpu = -1;
        if (i > 0 && s.proc_cpu_ticks >= 0 && c.samples[i - 1].proc_cpu_ticks >= 0) {
            const double dt = Ms(s.t_ns - c.samples[i - 1].t_ns) / 1000.0;
            cpu = dt > 0 ? (s.proc_cpu_ticks - c.samples[i - 1].proc_cpu_ticks) / USER_HZ_TICKS /
                               dt * 100.0
                         : -1;
        }
        rows.push_back({s.t_ns, fmt::format("SAMPLE,{:.6f},,,,,system,{:.3f},,,,,,,,,{}\n",
                                            ts(s.t_ns), cpu, CsvEscape(detail))});
        for (const auto& t : s.threads) {
            rows.push_back(
                {s.t_ns, fmt::format("THREAD_CPU,{:.6f},,,{},{},,{},,,,,,,,,delta_ticks\n",
                                     ts(s.t_ns), t.tid, CsvEscape(tname(t.tid)), t.delta_ticks)});
        }
    }
    std::stable_sort(rows.begin(), rows.end(),
                     [](const Row& x, const Row& y) { return x.t < y.t; });
    for (auto& r : rows) {
        o += r.text;
    }
    return o;
}

std::string RenderSummaryJson(const Capture& c, const Analysis& a) {
    std::string o = "{\n";
    o += "  \"schema\": \"azahar-perf-summary-1\",\n";
    o += "  \"device\": {";
    for (std::size_t i = 0; i < c.info.device.size(); ++i) {
        o += (i ? ", " : "") + JStr(c.info.device[i].first) + ": " + JStr(c.info.device[i].second);
    }
    o += "},\n  \"settings\": {";
    for (std::size_t i = 0; i < c.info.settings.size(); ++i) {
        o += (i ? ", " : "") + JStr(c.info.settings[i].first) + ": " +
             JStr(c.info.settings[i].second);
    }
    o += "},\n";
    o += fmt::format(
        "  \"session\": {{\"id\": {}, \"duration_s\": {}, \"frames\": {}, \"events\": {}, "
        "\"dropped_events\": {}, \"dropped_frames\": {}, \"worker_configuration\": "
        "{}}},\n",
        JStr(SessionId(c)), JNum(a.duration_s), c.frames.size(), c.events.size(), c.dropped_events,
        c.dropped_frames, JStr(WorkerConfigText(c)));
    const auto& f = a.frames;
    o += fmt::format("  \"frame_time_ms\": {{\"avg\": {}, \"median\": {}, \"p90\": {}, \"p95\": "
                     "{}, \"p99\": {}, \"max\": {}, \"stddev\": {}, "
                     "\"over_33_3\": {}, \"over_50\": {}, \"over_100\": {}, \"over_500\": {}, "
                     "\"longest_run_over_33_3\": {}, "
                     "\"longest_run_start_frame\": {}, \"longest_run_total_ms\": {}, "
                     "\"excess_over_33_3_ms\": {}}},\n",
                     JNum(f.avg_ms), JNum(f.median_ms), JNum(f.p90_ms), JNum(f.p95_ms),
                     JNum(f.p99_ms), JNum(f.max_ms), JNum(f.stddev_ms), f.over_33, f.over_50,
                     f.over_100, f.over_500, f.longest_run_over_33, f.longest_run_start_frame,
                     JNum(f.longest_run_total_ms), JNum(f.total_over_33_ms));
    o += "  \"emulation_thread_self_time_ms\": {";
    for (std::size_t i = 0; i < METRIC_COUNT; ++i) {
        o += fmt::format("{}\"{}\": {{\"total_ms\": {}, \"intervals\": {}}}", i ? ", " : "",
                         MetricName(static_cast<Metric>(i)), JNum(a.metric_total_ms[i]),
                         a.metric_total_count[i]);
    }
    o += "},\n  \"waits_1ms_plus\": {";
    bool first = true;
    for (std::size_t i = 0; i < a.wait_total_ms.size(); ++i) {
        if (a.wait_events[i]) {
            o += fmt::format("{}\"{}\": {{\"total_ms\": {}, \"count\": {}}}", first ? "" : ", ",
                             WaitCategoryName(static_cast<WaitCategory>(i)),
                             JNum(a.wait_total_ms[i]), a.wait_events[i]);
            first = false;
        }
    }
    o += "},\n  \"pools\": [";
    for (std::size_t i = 0; i < a.pools.size(); ++i) {
        const auto& p = a.pools[i];
        o += fmt::format(
            "{}{{\"name\": {}, \"workers_requested\": {}, \"workers_actual\": {}, \"tasks\": {}, "
            "\"startup_tasks\": {}, "
            "\"gameplay_tasks\": {}, \"failed\": {}, "
            "\"queue_ms\": {{\"avg\": {}, \"p95\": {}, \"max\": {}}}, \"exec_ms\": {{\"avg\": {}, "
            "\"p95\": {}, \"max\": {}}}, "
            "\"shader_wait_total_ms\": {}, \"pipeline_create_total_ms\": {}, \"max_queue_depth\": "
            "{}, \"max_running\": {}, "
            "\"busy_ms\": {}, \"idle_ms\": {}, \"utilization\": {}, \"cross_frame_tasks\": {}}}",
            i ? ", " : "", JStr(p.name), p.requested, p.workers, p.tasks_seen, p.startup_tasks,
            p.gameplay_tasks, p.failed, JNum(p.queue_avg_ms), JNum(p.queue_p95_ms),
            JNum(p.queue_max_ms), JNum(p.exec_avg_ms), JNum(p.exec_p95_ms), JNum(p.exec_max_ms),
            JNum(p.shader_wait_total_ms), JNum(p.create_total_ms), p.max_queue_depth, p.max_running,
            JNum(p.busy_ms), JNum(p.idle_ms), JNum(p.utilization), p.cross_frame_tasks);
    }
    o += "],\n  \"startup_counters\": {";
    for (std::size_t i = 0; i < STARTUP_COUNTER_COUNT; ++i) {
        o += fmt::format("{}\"{}\": {}", i ? ", " : "",
                         StartupCounterName(static_cast<StartupCounter>(i)), c.startup[i]);
    }
    o += fmt::format(
        "}},\n  \"cache_load_ms\": {}, \"startup_backlog_drained_after_load_ms\": {},\n",
        c.load_end_ns >= c.load_begin_ns && c.load_begin_ns
            ? JNum(Ms(c.load_end_ns - c.load_begin_ns))
            : "null",
        c.startup_drained_ns && c.startup_drained_ns >= c.load_end_ns
            ? JNum(Ms(c.startup_drained_ns - c.load_end_ns))
            : "null");
    o += "  \"counters\": {";
    for (std::size_t i = 0; i < COUNTER_COUNT; ++i) {
        o += fmt::format("{}\"{}\": {}", i ? ", " : "", CounterName(static_cast<Counter>(i)),
                         c.counters[i]);
    }
    o += "},\n";
    o += fmt::format("  \"system\": {{\"proc_cpu_avg_percent\": {}, \"proc_cpu_max_percent\": {}, "
                     "\"rss_max_kb\": {}, "
                     "\"native_heap_max_kb\": {}, \"mem_available_min_kb\": {}, "
                     "\"thermal_status_max\": {}, \"battery_temp_max_c10\": {}, "
                     "\"thermal_zone_max_mc\": {}, \"cpu_freq_min_khz\": {}, \"cpu_freq_max_khz\": "
                     "{}, \"psi_memory_max_x100\": {}}},\n",
                     a.proc_cpu_avg_percent < 0 ? "null" : JNum(a.proc_cpu_avg_percent),
                     a.proc_cpu_max_percent < 0 ? "null" : JNum(a.proc_cpu_max_percent),
                     a.rss_max_kb < 0 ? "null" : std::to_string(a.rss_max_kb),
                     a.native_heap_max_kb < 0 ? "null" : std::to_string(a.native_heap_max_kb),
                     a.mem_available_min_kb < 0 ? "null" : std::to_string(a.mem_available_min_kb),
                     a.thermal_status_max < 0 ? "null" : std::to_string(a.thermal_status_max),
                     a.battery_temp_max_c10 < 0 ? "null" : std::to_string(a.battery_temp_max_c10),
                     a.thermal_zone_max_mc < 0 ? "null" : std::to_string(a.thermal_zone_max_mc),
                     a.cpu_freq_min_khz < 0 ? "null" : std::to_string(a.cpu_freq_min_khz),
                     a.cpu_freq_max_khz < 0 ? "null" : std::to_string(a.cpu_freq_max_khz),
                     a.psi_max_x100 < 0 ? "null" : std::to_string(a.psi_max_x100));
    o += fmt::format(
        "  \"overhead\": {{\"estimated_ms\": {}, \"clock_read_ns\": {}, \"counter_add_ns\": {}, "
        "\"event_write_ns\": {}, \"method\": \"call counts x measured unit cost\"}},\n",
        JNum(Ms(c.overhead_estimate_ns)), c.calibration_ns[0], c.calibration_ns[1],
        c.calibration_ns[2]);
    o += fmt::format("  \"stall_count\": {},\n  \"stalls\": [", a.stall_count);
    for (std::size_t i = 0; i < a.stalls.size(); ++i) {
        const auto& s = a.stalls[i];
        o += fmt::format("{}{{\"frame\": {}, \"start_s\": {}, \"duration_ms\": {}, \"level\": {}, "
                         "\"dominant\": {}, \"dominant_ms\": {}, \"unaccounted_ms\": {}}}",
                         i ? ", " : "", s.frame, JNum(s.start_s), JNum(s.duration_ms),
                         JStr(LevelName(s.level)), JStr(s.dominant), JNum(s.dominant_ms),
                         JNum(s.unaccounted_ms));
    }
    o += "],\n  \"findings\": [";
    for (std::size_t i = 0; i < a.findings.size(); ++i) {
        const auto& fd = a.findings[i];
        o += fmt::format("{}{{\"level\": {}, \"title\": {}, \"evidence\": {}}}", i ? ", " : "",
                         JStr(LevelName(fd.level)), JStr(fd.title), JStr(fd.evidence));
    }
    o += "]\n}\n";
    return o;
}

} // namespace PerfDiag
