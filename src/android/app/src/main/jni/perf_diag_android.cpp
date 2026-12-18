// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

#include <fstream>
#include <mutex>
#include <thread>

#include <sys/system_properties.h>
#include <unistd.h>

#include <fmt/format.h>

#include "common/file_util.h"
#include "common/perf_diag.h"
#include "common/scm_rev.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/loader/loader.h"
#include "jni/perf_diag_android.h"
#include "jni/performance_hint.h"
#include "video_core/renderer_vulkan/vk_worker_config.h"

namespace PerfDiagAndroid {

namespace {

std::mutex g_mutex;
std::string g_status = "idle";

void SetStatus(std::string s) {
    std::lock_guard lock{g_mutex};
    g_status = std::move(s);
}

std::string Prop(const char* name) {
    char value[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, value) > 0) {
        return value;
    }
    return "unavailable";
}

template <class T>
std::string Effective(const T& setting, const char* default_text) {
    // The value is what the emulator actually uses after loading the configuration and any
    // per-game override; the default of the source code is shown only for comparison.
    return fmt::format("{} (effective; source: {}; code default: {})", setting.GetValue(),
                       setting.UsingGlobal() ? "global configuration" : "per-game override",
                       default_text);
}

std::string FileSize(const std::string& path) {
    if (!FileUtil::Exists(path)) {
        return "missing";
    }
    return fmt::format("{} bytes", FileUtil::GetSize(path));
}

PerfDiag::SessionInfo BuildInfo() {
    PerfDiag::SessionInfo info;
    auto& d = info.device;
    d.emplace_back("manufacturer", Prop("ro.product.manufacturer"));
    d.emplace_back("model", Prop("ro.product.model"));
    d.emplace_back("device", Prop("ro.product.device"));
    d.emplace_back("soc_manufacturer", Prop("ro.soc.manufacturer"));
    d.emplace_back("soc_model", Prop("ro.soc.model"));
    d.emplace_back("board_platform", Prop("ro.board.platform"));
    d.emplace_back("hardware", Prop("ro.hardware"));
    d.emplace_back("android_release", Prop("ro.build.version.release"));
    d.emplace_back("android_sdk", Prop("ro.build.version.sdk"));
    d.emplace_back("android_security_patch", Prop("ro.build.version.security_patch"));
    d.emplace_back("cpu_cores_online", std::to_string(sysconf(_SC_NPROCESSORS_ONLN)));
    d.emplace_back("ram_total_pages_x_pagesize",
                   fmt::format("{} MB", static_cast<long long>(sysconf(_SC_PHYS_PAGES)) *
                                            sysconf(_SC_PAGESIZE) / 1048576));
    d.emplace_back("emulator_build", Common::g_build_fullname);
    d.emplace_back("emulator_version", Common::g_build_version);
    d.emplace_back("emulator_commit", Common::g_scm_rev);
    d.emplace_back("emulator_branch", Common::g_scm_branch);
    d.emplace_back("emulator_build_variant", Common::g_build_variant);
#ifdef NDEBUG
    d.emplace_back("native_build_type", "NDEBUG (release flags)");
#else
    d.emplace_back("native_build_type", "debug (NDEBUG not defined)");
#endif

    auto& s = info.settings;
    const auto& v = Settings::values;
    s.emplace_back("graphics_api", Effective(v.graphics_api, "Vulkan on Android builds"));
    s.emplace_back("Renderer_AsyncShaders", Effective(v.async_shader_compilation, "false"));
    s.emplace_back("Renderer_AsyncPresentation", Effective(v.async_presentation, "true"));
    s.emplace_back("Renderer_SpirvShaderGen", Effective(v.spirv_shader_gen, "true"));
    s.emplace_back("Renderer_DisableSpirvOptimizer", Effective(v.disable_spirv_optimizer, "true"));
    s.emplace_back("Renderer_UseHwShader", Effective(v.use_hw_shader, "true"));
    s.emplace_back("Renderer_ShadersAccurateMul", Effective(v.shaders_accurate_mul, "false"));
    s.emplace_back("Renderer_UseDiskShaderCache", Effective(v.use_disk_shader_cache, "true"));
    s.emplace_back("internal_resolution_factor", Effective(v.resolution_factor, "1"));
    s.emplace_back("texture_filter",
                   fmt::format("{}", static_cast<int>(v.texture_filter.GetValue())));
    s.emplace_back("antialiasing", fmt::format("{}", static_cast<int>(v.antialiasing.GetValue())));
    s.emplace_back("vsync", Effective(v.use_vsync, "false on Android"));
    s.emplace_back("frame_limit_percent_effective", fmt::format("{}", Settings::GetFrameLimit()));
    s.emplace_back("frame_limit_configured", Effective(v.frame_limit, "100"));
    s.emplace_back("limit_frames_ahead_of_gpu",
                   Effective(v.use_limit_frames_ahead_of_gpu, "false"));
    s.emplace_back("skip_duplicate_frames", Effective(v.use_skip_duplicate_frames, "false"));
    s.emplace_back("delay_game_render_thread_us", Effective(v.delay_game_render_thread_us, "0"));
    s.emplace_back("cpu_jit_enabled", fmt::format("{}", v.use_cpu_jit.GetValue()));
    s.emplace_back("cpu_clock_percentage", Effective(v.cpu_clock_percentage, "100"));
    s.emplace_back("shader_jit_enabled", fmt::format("{}", v.use_shader_jit.GetValue()));
    s.emplace_back("new_3ds", Effective(v.is_new_3ds, "true"));
    s.emplace_back("custom_textures", Effective(v.custom_textures, "false"));
    s.emplace_back("worker_config_requested_next_start",
                   fmt::format("pipeline={} shader={} (applies at the next game start; the "
                               "running pools are in the pool counters: requested/actual)",
                               Vulkan::WorkerConfig::Pipeline(), Vulkan::WorkerConfig::Shader()));
    s.emplace_back("adpf", PerformanceHintSession::DiagnosticStatus() +
                               "; target ratio 0.5 x frame time (source constant)");

    u64 program_id = 0;
    if (Core::System::GetInstance().GetAppLoader().ReadProgramId(program_id) ==
        Loader::ResultStatus::Success) {
        const std::string dir = FileUtil::GetUserPath(FileUtil::UserPath::ShaderDir);
        s.emplace_back("title_id", fmt::format("{:016X}", program_id));
        for (const char* type : {"vs", "fs", "gs", "pl"}) {
            s.emplace_back(fmt::format("shader_disk_cache_{}", type),
                           FileSize(fmt::format("{}vulkan/transferable/{:016X}_{}.vkch", dir,
                                                program_id, type)));
        }
    }
    return info;
}

bool WriteFile(const std::string& path, const std::string& text) {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out << text;
    return static_cast<bool>(out);
}

} // namespace

bool Start() {
    if (PerfDiag::GetState() != PerfDiag::State::Idle || Status() == "exporting") {
        return false;
    }
    if (!PerfDiag::Start(BuildInfo())) {
        return false;
    }
    SetStatus("recording");
    return true;
}

bool StopAndExport(const std::string& directory) {
    if (PerfDiag::GetState() != PerfDiag::State::Recording) {
        return false;
    }
    SetStatus("exporting");
    std::thread{[directory] {
        PerfDiag::Capture capture;
        if (!PerfDiag::Stop(capture)) {
            SetStatus("error: not recording");
            return;
        }
        const PerfDiag::Analysis analysis = PerfDiag::Analyze(capture);
        FileUtil::CreateFullPath(directory + "/");
        const bool ok = WriteFile(directory + "/Azahar_Performance_Report.txt",
                                  PerfDiag::RenderTextReport(capture, analysis)) &&
                        WriteFile(directory + "/Azahar_Performance_Events.csv",
                                  PerfDiag::RenderEventsCsv(capture)) &&
                        WriteFile(directory + "/Azahar_Performance_Summary.json",
                                  PerfDiag::RenderSummaryJson(capture, analysis));
        SetStatus(ok ? "ready" : "error: could not write the report files");
    }}.detach();
    return true;
}

std::string Status() {
    std::lock_guard lock{g_mutex};
    return g_status;
}

} // namespace PerfDiagAndroid
