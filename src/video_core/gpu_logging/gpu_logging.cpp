// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/gpu_logging/gpu_logging.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <mutex>
#include <ranges>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_set>

#include <fmt/format.h>
#include <openssl/evp.h>

#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/literals.h"
#include "common/logging.h"
#include "common/settings.h"

namespace GPU::Logging {

namespace {
std::string HexEncode(std::span<const u8> bytes) {
    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(bytes.size() * 2);
    for (const u8 byte : bytes) {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 0x0f]);
    }
    return result;
}

u64 FnvHash(std::span<const u8> bytes) {
    u64 hash = 14695981039346656037ULL;
    for (const u8 byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    hash ^= static_cast<u64>(bytes.size());
    hash *= 1099511628211ULL;
    return hash;
}

std::string Sha256Hex(std::span<const u8> bytes) {
    std::array<u8, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_size = 0;
    if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &digest_size,
                   EVP_sha256(), nullptr) != 1) {
        return "sha256_error";
    }
    return HexEncode(std::span<const u8>(digest.data(), digest_size));
}
} // namespace

// Static instance
static GPULogger* g_instance = nullptr;

GPULogger& GPULogger::GetInstance() {
    if (!g_instance) {
        g_instance = new GPULogger();
    }
    return *g_instance;
}

GPULogger::GPULogger() = default;

GPULogger::~GPULogger() {
    Shutdown();
}

void GPULogger::Initialize(LogLevel level, DriverType driver) {
    if (initialized) {
        LOG_WARNING(Render_Vulkan, "[GPU Logging] Already initialized");
        return;
    }

    current_level = level;
    detected_driver = driver;

    if (current_level == LogLevel::Off) {
        return;
    }

    // Create log directory
    using namespace Common::FS;
    const auto& log_dir = GetEdenPath(EdenPath::LogDir);
    [[maybe_unused]] const bool log_dir_created = CreateDir(log_dir);

    // Create GPU crashes directory
    const auto crashes_dir = log_dir / "gpu_crashes";
    [[maybe_unused]] const bool crashes_dir_created = CreateDir(crashes_dir);

    // Open GPU log file
    const auto gpu_log_path = log_dir / "eden_gpu.log";

    // Rotate old log
    const auto old_log_path = log_dir / "eden_gpu.log.old.txt";
    RemoveFile(old_log_path);
    [[maybe_unused]] const bool log_renamed = RenameFile(gpu_log_path, old_log_path);

    // Open new log file
    gpu_log_file = std::make_unique<Common::FS::IOFile>(
        gpu_log_path, Common::FS::FileAccessMode::Write, Common::FS::FileType::TextFile);

    if (!gpu_log_file->IsOpen()) {
        LOG_ERROR(Render_Vulkan, "[GPU Logging] Failed to open GPU log file");
        return;
    }

    // Initialize ring buffer
    call_ring_buffer.resize(ring_buffer_size);

    // Write header
    const char* driver_name = "Unknown";
    switch (detected_driver) {
    case DriverType::Turnip:
        driver_name = "Turnip (Mesa Freedreno)";
        break;
    case DriverType::Qualcomm:
        driver_name = "Qualcomm Proprietary";
        break;
    default:
        driver_name = "Unknown";
        break;
    }

    const char* level_name = "Unknown";
    switch (current_level) {
    case LogLevel::Off:
        level_name = "Off";
        break;
    case LogLevel::Errors:
        level_name = "Errors";
        break;
    case LogLevel::Standard:
        level_name = "Standard";
        break;
    case LogLevel::Verbose:
        level_name = "Verbose";
        break;
    case LogLevel::All:
        level_name = "All";
        break;
    }

    const auto header = fmt::format(
        "=== Eden GPU Logging Started ===\n"
        "Timestamp: {}\n"
        "Log Level: {}\n"
        "Driver: {}\n"
        "Ring Buffer Size: {}\n"
        "================================\n\n",
        FormatTimestamp(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())),
        level_name, driver_name, ring_buffer_size);

    WriteToLog(header);

    // Note: Crash handler is initialized independently in EmulationSession::InitializeSystem()
    // to ensure it remains active even if Vulkan device initialization fails

    initialized = true;
    LOG_INFO(Render_Vulkan, "[GPU Logging] Initialized with level: {}, driver: {}", level_name,
             driver_name);
}

void GPULogger::Shutdown() {
    if (!initialized) {
        return;
    }
    {
        std::lock_guard capture_lock{skyrim_capture_mutex};
        if (skyrim_mark_active) {
            FlushSkyrimCaptureWindowLocked();
        }
        skyrim_capture_events.clear();
        skyrim_payload_ids.clear();
    }

    // Write statistics
    const auto stats = fmt::format(
        "\n=== GPU Logging Statistics ===\n"
        "Total Vulkan Calls: {}\n"
        "Total Memory Allocations: {}\n"
        "Total Memory Deallocations: {}\n"
        "Peak Memory Usage: {}\n"
        "Current Memory Usage: {}\n"
        "Log Size: {} bytes\n"
        "==============================\n",
        total_vulkan_calls, total_allocations, total_deallocations,
        FormatMemorySize(peak_allocated_bytes), FormatMemorySize(current_allocated_bytes),
        bytes_written);

    WriteToLog(stats);

    // Close file
    if (gpu_log_file) {
        gpu_log_file->Flush();
        gpu_log_file->Close();
        gpu_log_file.reset();
    }

    // Note: Crash handler is NOT shut down here - it remains active throughout app lifetime
    // It will be shut down when EmulationSession is destroyed

    initialized = false;
    LOG_INFO(Render_Vulkan, "[GPU Logging] Shutdown complete");
}

u64 GPULogger::AppendSkyrimCaptureEvent(const char* kind, const std::string& message,
                                         const std::string& payload_id) {
    if (!initialized || current_level == LogLevel::Off) {
        return 0;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        now.time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::lock_guard lock{skyrim_capture_mutex};

    if (std::string_view(kind) == "payload" &&
        !skyrim_payload_ids.insert(payload_id).second) {
        return 0;
    }

    const u64 event_id = ++skyrim_next_event_id;
    const std::string line = fmt::format(
        "[{}] [SkyrimCapture] event_id={} frame_id={} config_id={} wall_ms={} type={} {}\n",
        FormatTimestamp(mono), event_id, skyrim_frame_id, skyrim_config_event_id, wall,
        kind, message);
    skyrim_capture_events.push_back(SkyrimCaptureEvent{
        .frame_id = skyrim_frame_id,
        .event_id = event_id,
        .kind = kind,
        .payload_id = payload_id,
        .line = line,
    });
    skyrim_capture_event_count.fetch_add(1, std::memory_order_relaxed);

    if (std::string_view(kind) == "draw") {
        ++skyrim_draw_events;
    } else if (std::string_view(kind) == "cb" ||
               std::string_view(kind) == "cb1_integrity") {
        ++skyrim_cb_events;
        if (message.find("read_skipped") != std::string::npos ||
            message.find("read=skipped") != std::string::npos) {
            ++skyrim_skipped_cb_events;
        }
    } else if (std::string_view(kind) == "resource") {
        ++skyrim_resource_events;
    } else if (std::string_view(kind) == "attachment") {
        ++skyrim_attachment_events;
    } else if (std::string_view(kind) == "payload") {
        ++skyrim_payload_events;
    } else if (std::string_view(kind) == "mark") {
        ++skyrim_mark_events;
    }

    if (std::string_view(kind) == "draw" &&
        message.find("0xd51dd8e22a73bdd4") != std::string::npos) {
        const auto token = [&message](std::string_view name) {
            const size_t start = message.find(name);
            if (start == std::string::npos) {
                return std::string{"unavailable"};
            }
            const size_t value_start = start + name.size();
            const size_t end = message.find_first_of(" \t\r\n", value_start);
            return message.substr(value_start, end == std::string::npos
                                                   ? std::string::npos
                                                   : end - value_start);
        };
        const std::string pipeline_key = token("pipeline_key_hash=");
        const std::string caster = token("caster_identity=");
        ++skyrim_d51_pipeline_draw_counts[{skyrim_frame_id, pipeline_key}];
        ++skyrim_d51_caster_draw_counts[{skyrim_frame_id, pipeline_key, caster}];
    }

    constexpr size_t MAX_CAPTURE_EVENTS = 200000;
    while (skyrim_capture_events.size() > MAX_CAPTURE_EVENTS) {
        const auto& oldest = skyrim_capture_events.front();
        if (oldest.kind == "payload" && !oldest.payload_id.empty()) {
            skyrim_payload_ids.erase(oldest.payload_id);
            ++skyrim_dropped_payload_events;
        } else if (oldest.kind == "draw") {
            ++skyrim_dropped_draw_events;
        } else if (oldest.kind == "cb" || oldest.kind == "cb1_integrity") {
            ++skyrim_dropped_cb_events;
        } else if (oldest.kind == "resource") {
            ++skyrim_dropped_resource_events;
        }
        skyrim_capture_events.pop_front();
        ++skyrim_dropped_events;
    }
    return event_id;
}

u64 GPULogger::CurrentSkyrimFrameId() const {
    std::lock_guard lock{skyrim_capture_mutex};
    return skyrim_frame_id;
}

bool GPULogger::RequestSkyrimCaptureMark() {
    if (!initialized || current_level == LogLevel::Off) {
        return false;
    }
    std::lock_guard lock{skyrim_capture_mutex};
    if (skyrim_mark_requested || skyrim_mark_active) {
        return false;
    }
    skyrim_mark_requested = true;
    return true;
}

void GPULogger::LogSkyrimFrameBoundary() {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        now.time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    std::lock_guard lock{skyrim_capture_mutex};
    ++skyrim_frame_id;
    double interval_ms = 0.0;
    if (skyrim_has_frame_time) {
        interval_ms = std::chrono::duration<double, std::milli>(
            now - skyrim_last_frame_time).count();
        skyrim_frame_samples.push_back({skyrim_frame_id, interval_ms});
    }
    skyrim_last_frame_time = now;
    skyrim_has_frame_time = true;

    const u64 frame_event_id = ++skyrim_next_event_id;
    skyrim_capture_events.push_back(SkyrimCaptureEvent{
        .frame_id = skyrim_frame_id,
        .event_id = frame_event_id,
        .kind = "frame",
        .line = fmt::format(
            "[{}] [SkyrimCapture] event_id={} frame_id={} config_id={} wall_ms={} "
            "type=frame_boundary frame_interval_ms={}\n",
            FormatTimestamp(mono), frame_event_id, skyrim_frame_id,
            skyrim_config_event_id, wall, interval_ms),
    });
    skyrim_capture_event_count.fetch_add(1, std::memory_order_relaxed);

    if (skyrim_mark_requested && !skyrim_mark_active) {
        skyrim_mark_requested = false;
        skyrim_mark_active = true;
        skyrim_mark_frame_id = skyrim_frame_id;
        const u64 mark_event_id = ++skyrim_next_event_id;
        skyrim_capture_events.push_back(SkyrimCaptureEvent{
            .frame_id = skyrim_frame_id,
            .event_id = mark_event_id,
            .kind = "mark",
            .line = fmt::format(
                "[{}] [SkyrimCapture] event_id={} frame_id={} config_id={} wall_ms={} "
                "type=mark mark_frame={} monotonic_us={} pre_frames_target=600 "
                "post_frames_target=60\\n",
                FormatTimestamp(mono), mark_event_id, skyrim_frame_id,
                skyrim_config_event_id, wall, skyrim_mark_frame_id, mono.count()),
        });
        ++skyrim_mark_events;
        skyrim_capture_event_count.fetch_add(1, std::memory_order_relaxed);
    }

    while (skyrim_frame_samples.size() > 661) {
        skyrim_frame_samples.pop_front();
    }
    // Before the mark, retain frames [current-599,current]. Once the mark is
    // latched, freeze this pre-roll and do not evict it during the 60 post frames.
    if (!skyrim_mark_active) {
        const u64 oldest_frame = skyrim_frame_id > 600 ? skyrim_frame_id - 600 : 0;
        while (!skyrim_capture_events.empty() &&
               skyrim_capture_events.front().frame_id < oldest_frame) {
            const auto& oldest = skyrim_capture_events.front();
            if (oldest.kind == "payload" && !oldest.payload_id.empty()) {
                skyrim_payload_ids.erase(oldest.payload_id);
            }
            // Normal pre-roll retention pruning is not capture loss.
            skyrim_capture_events.pop_front();
        }
    }

    if (skyrim_mark_active && skyrim_frame_id >= skyrim_mark_frame_id + 60) {
        FlushSkyrimCaptureWindowLocked();
    }
}

void GPULogger::FlushSkyrimCaptureWindowLocked() {
    if (!skyrim_mark_active || skyrim_capture_events.empty()) {
        skyrim_mark_active = false;
        return;
    }

    std::vector<double> before;
    std::vector<double> after;
    for (const auto& sample : skyrim_frame_samples) {
        if (sample.frame_id < skyrim_mark_frame_id &&
            sample.frame_id + 600 >= skyrim_mark_frame_id) {
            before.push_back(sample.interval_ms);
        } else if (sample.frame_id > skyrim_mark_frame_id &&
                   sample.frame_id <= skyrim_mark_frame_id + 60) {
            after.push_back(sample.interval_ms);
        }
    }
    const auto percentile = [](std::vector<double> values, double p) {
        if (values.empty()) {
            return 0.0;
        }
        std::sort(values.begin(), values.end());
        const size_t index = static_cast<size_t>(
            std::ceil(p * static_cast<double>(values.size()))) - 1;
        return values[(std::min)(index, values.size() - 1)];
    };
    const u64 post_frames = skyrim_frame_id - skyrim_mark_frame_id;
    const u64 pre_frames = before.size();

    WriteToLog(fmt::format(
        "\n=== Skyrim Build A v6 Capture Window ===\n"
        "Mark frame: {}\n"
        "Window frames: before={} after={} target_before=600 target_after=60\n"
        "Events: total={} draw={} cb={} resource={} attachment={} payload={} mark=1\n"
        "Skipped: cb={} dropped_events={}\n"
        "Frame intervals (ms; descriptive, not an isolated on/off overhead test): "
        "pre_count={} pre_median={} pre_p95={} post_count={} post_median={} post_p95={}\n"
        "========================================\n",
        skyrim_mark_frame_id, pre_frames, post_frames, skyrim_capture_events.size(),
        skyrim_draw_events, skyrim_cb_events, skyrim_resource_events,
        skyrim_attachment_events, skyrim_payload_events, skyrim_skipped_cb_events,
        skyrim_dropped_events, before.size(), percentile(before, 0.50),
        percentile(before, 0.95), after.size(), percentile(after, 0.50),
        percentile(after, 0.95)));

    for (const auto& event : skyrim_capture_events) {
        WriteToLog(event.line);
    }
    WriteToLog(fmt::format(
        "[SkyrimCaptureSummary] mark_frame={} pre_frames={} post_frames={} "
        "draw_events={} cb_events={} resource_events={} attachment_events={} "
        "payload_records={} mark_events={} skipped_cb_events={} dropped_events={} "
        "dropped_draws={} dropped_cb={} dropped_resources={} dropped_payloads={}\n",
        skyrim_mark_frame_id, pre_frames, post_frames, skyrim_draw_events,
        skyrim_cb_events, skyrim_resource_events, skyrim_attachment_events,
        skyrim_payload_events, skyrim_mark_events, skyrim_skipped_cb_events,
        skyrim_dropped_events, skyrim_dropped_draw_events, skyrim_dropped_cb_events,
        skyrim_dropped_resource_events, skyrim_dropped_payload_events));
    for (const auto& [key, count] : skyrim_d51_pipeline_draw_counts) {
        WriteToLog(fmt::format(
            "[SkyrimD51PipelineDrawCount] frame_id={} pipeline_key_hash={} actual_draws={}\n",
            key.first, key.second, count));
    }
    for (const auto& [key, count] : skyrim_d51_caster_draw_counts) {
        WriteToLog(fmt::format(
            "[SkyrimD51CasterDrawCount] frame_id={} pipeline_key_hash={} caster_identity={} "
            "actual_draws={}\n",
            std::get<0>(key), std::get<1>(key), std::get<2>(key), count));
    }

    {
        std::lock_guard file_lock{file_mutex};
        if (gpu_log_file && gpu_log_file->IsOpen()) {
            gpu_log_file->Flush();
        }
    }
    skyrim_capture_events.clear();
    skyrim_payload_ids.clear();
    skyrim_mark_active = false;
    skyrim_mark_requested = false;
    skyrim_mark_frame_id = 0;
    skyrim_dropped_events = 0;
    skyrim_draw_events = 0;
    skyrim_cb_events = 0;
    skyrim_resource_events = 0;
    skyrim_attachment_events = 0;
    skyrim_payload_events = 0;
    skyrim_skipped_cb_events = 0;
    skyrim_dropped_draw_events = 0;
    skyrim_dropped_cb_events = 0;
    skyrim_dropped_resource_events = 0;
    skyrim_dropped_payload_events = 0;
    skyrim_mark_events = 0;
    skyrim_d51_pipeline_draw_counts.clear();
    skyrim_d51_caster_draw_counts.clear();
}

u64 GPULogger::LogSkyrimCaptureConfig(const std::string& config) {
    {
        std::lock_guard lock{skyrim_capture_mutex};
        if (skyrim_config_event_id != 0) {
            return skyrim_config_event_id;
        }
        skyrim_capture_config_logged = true;
    }
    const u64 event_id = AppendSkyrimCaptureEvent("config", config);
    {
        std::lock_guard lock{skyrim_capture_mutex};
        skyrim_config_event_id = event_id;
    }
    // Preserve the immutable configuration outside the rolling window as well.
    WriteToLog(fmt::format("[SkyrimSessionConfig] config_id={} {}\n", event_id, config));
    return event_id;
}

void GPULogger::SetSkyrimCB1Target(u64 gpu_address, u64 cpu_address,
                                  u64 binding_generation) {
    std::lock_guard lock{skyrim_capture_mutex};
    if (skyrim_cb1_cpu_address != cpu_address ||
        skyrim_cb1_gpu_address != gpu_address ||
        skyrim_cb1_binding_generation != binding_generation) {
        skyrim_cb1_upload = {};
        skyrim_cb1_last_draw_upload_event_id = 0;
    }
    skyrim_cb1_gpu_address = gpu_address;
    skyrim_cb1_cpu_address = cpu_address;
    skyrim_cb1_binding_generation = binding_generation;
}

void GPULogger::ObserveSkyrimCB1Upload(u64 cpu_address, std::span<const u8> data,
                                      uintptr_t host_buffer, u64 host_offset,
                                      u64 source_buffer_cpu_address) {
    if (data.empty() || !initialized || current_level == LogLevel::Off) {
        return;
    }
    std::array<u8, 32> snapshot{};
    bool complete = false;
    u64 guest_address = 0;
    u64 binding_generation = 0;
    uintptr_t resource = host_buffer;
    u64 resource_offset = host_offset;
    u64 source_identity = source_buffer_cpu_address;
    {
        std::lock_guard lock{skyrim_capture_mutex};
        if (skyrim_cb1_cpu_address == 0) {
            return;
        }
        const u64 target_start = skyrim_cb1_cpu_address;
        const u64 target_end = target_start + 32;
        const u64 source_end = cpu_address + data.size();
        const u64 overlap_start = (std::max)(target_start, cpu_address);
        const u64 overlap_end = (std::min)(target_end, source_end);
        if (overlap_start >= overlap_end) {
            return;
        }
        const size_t source_offset = static_cast<size_t>(overlap_start - cpu_address);
        const size_t target_offset = static_cast<size_t>(overlap_start - target_start);
        const size_t amount = static_cast<size_t>(overlap_end - overlap_start);
        // Never combine bytes from different upload generations into a synthetic
        // full payload. This observer emits only when one upload covers all 32 bytes.
        skyrim_cb1_upload.valid.fill(false);
        skyrim_cb1_upload.observed = false;
        skyrim_cb1_upload.upload_event_id = 0;
        std::memcpy(skyrim_cb1_upload.bytes.data() + target_offset,
                    data.data() + source_offset, amount);
        std::fill_n(skyrim_cb1_upload.valid.begin() + target_offset, amount, true);
        skyrim_cb1_upload.host_buffer = resource;
        skyrim_cb1_upload.host_offset = resource_offset + source_offset;
        skyrim_cb1_upload.source_buffer_cpu_address = source_identity;
        complete = std::all_of(skyrim_cb1_upload.valid.begin(),
                               skyrim_cb1_upload.valid.end(), [](bool v) { return v; });
        if (!complete) {
            return;
        }
        snapshot = skyrim_cb1_upload.bytes;
        guest_address = skyrim_cb1_gpu_address;
        binding_generation = skyrim_cb1_binding_generation;
    }

    const std::string bytes_hex = HexEncode(snapshot);
    const u64 event_id = AppendSkyrimCaptureEvent(
        "cb1_upload",
        fmt::format("gpu_va={:#x} binding_generation={} cpu_range={:#x}+32 "
                    "source_resource_id={:#x} host_buffer={:#x} host_offset={} "
                    "bytes=32 payload_hash={:#x} data={}",
                    guest_address, binding_generation, cpu_address, source_identity,
                    resource, resource_offset, FnvHash(snapshot), bytes_hex));
    if (event_id != 0) {
        std::lock_guard lock{skyrim_capture_mutex};
        skyrim_cb1_upload.observed = true;
        skyrim_cb1_upload.upload_event_id = event_id;
        skyrim_cb1_upload.binding_generation = binding_generation;
    }
}

void GPULogger::LogSkyrimCB1ReadPair(u64 draw_sequence, size_t stage, u64 gpu_address,
                                    u64 binding_generation, std::span<const u8> first,
                                    std::span<const u8> second, bool read_attempted) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }
    bool upload_available = false;
    bool upload_since_previous_draw = false;
    bool first_matches_upload = false;
    bool second_matches_upload = false;
    u64 upload_event_id = 0;
    uintptr_t host_buffer = 0;
    u64 host_offset = 0;
    u64 source_resource_id = 0;
    u64 upload_binding_generation = 0;
    bool upload_state_observed = false;
    std::array<u8, 32> upload_bytes{};
    {
        std::lock_guard lock{skyrim_capture_mutex};
        upload_state_observed = skyrim_cb1_upload.observed;
        upload_available = upload_state_observed;
        upload_event_id = skyrim_cb1_upload.upload_event_id;
        upload_binding_generation = skyrim_cb1_upload.binding_generation;
        if (upload_available && upload_binding_generation != binding_generation) {
            upload_available = false;
        }
        upload_since_previous_draw =
            upload_available && upload_event_id > skyrim_cb1_last_draw_upload_event_id;
        skyrim_cb1_last_draw_upload_event_id = upload_event_id;
        if (upload_available) {
            upload_bytes = skyrim_cb1_upload.bytes;
            host_buffer = skyrim_cb1_upload.host_buffer;
            host_offset = skyrim_cb1_upload.host_offset;
            source_resource_id = skyrim_cb1_upload.source_buffer_cpu_address;
        }
    }
    const bool samples_equal = first.size() == second.size() &&
        std::equal(first.begin(), first.end(), second.begin(), second.end());
    if (upload_available && first.size() == upload_bytes.size()) {
        first_matches_upload = std::equal(first.begin(), first.end(), upload_bytes.begin());
    }
    if (upload_available && second.size() == upload_bytes.size()) {
        second_matches_upload = std::equal(second.begin(), second.end(), upload_bytes.begin());
    }
    const char* upload_status = !upload_state_observed
        ? "upload_not_observed"
        : (upload_binding_generation != binding_generation
               ? "upload_from_different_binding_generation"
               : (upload_since_previous_draw ? "upload_observed_since_previous_draw"
                                             : "no_upload_since_previous_draw"));
    AppendSkyrimCaptureEvent(
        "cb1_integrity",
        fmt::format("draw_seq={} stage={} gpu_va={:#x} binding_generation={} "
                    "read_status={} sample_a_bytes={} sample_b_bytes={} samples_equal={} "
                    "sample_a_hash={:#x} sample_b_hash={:#x} sample_a={} sample_b={} "
                    "upload_status={} upload_event_id={} upload_binding_generation={} "
                    "upload_source_resource_id={:#x} upload_host_buffer={:#x} upload_host_offset={} "
                    "sample_a_matches_upload={} sample_b_matches_upload={} upload_bytes={}",
                    draw_sequence, stage, gpu_address, binding_generation,
                    read_attempted ? "read_attempted_no_status_return" : "read_skipped",
                    first.size(), second.size(), samples_equal,
                    FnvHash(first), FnvHash(second), HexEncode(first),
                    HexEncode(second), upload_status, upload_event_id, upload_binding_generation,
                    source_resource_id, host_buffer, host_offset, first_matches_upload,
                    second_matches_upload,
                    upload_available ? HexEncode(upload_bytes) : std::string{"unavailable"}));
}

void GPULogger::LogSkyrimCB2RawHandles(
    u64 draw_sequence, size_t stage, u32 slot, u64 gpu_address, u64 binding_generation,
    const std::array<u64, 3>& words, bool read_attempted) {
    AppendSkyrimCaptureEvent(
        "cb2_handles",
        fmt::format("draw_seq={} stage={} slot={} gpu_va={:#x} binding_generation={} "
                    "read_status={} word_0x20={:#x} word_0x28={:#x} word_0x90={:#x} "
                    "resolution=raw_only_unresolved",
                    draw_sequence, stage, slot, gpu_address, binding_generation,
                    read_attempted ? "read_attempted_no_status_return" : "read_skipped",
                    words[0], words[1], words[2]));
}

void GPULogger::LogSkyrimD51Annotations(u64 draw_sequence, std::span<const u8> cb15) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }
    std::array<u32, 16> words{};
    std::array<float, 16> values{};
    const bool captured = cb15.size() >= 192;
    if (captured) {
        std::memcpy(words.data(), cb15.data() + 128, sizeof(words));
        std::memcpy(values.data(), cb15.data() + 128, sizeof(values));
    }
    std::string raw_words;
    std::string float_values;
    for (size_t i = 0; i < words.size(); ++i) {
        if (i != 0) {
            raw_words += ",";
            float_values += ",";
        }
        raw_words += fmt::format("{:#x}", words[i]);
        float_values += fmt::format("{}", values[i]);
    }
    AppendSkyrimCaptureEvent(
        "d51_vertex_matrix",
        fmt::format("draw_seq={} source=vertex_CB15_vectors8_11 byte_offset=128 "
                    "capture_status={} raw_u32=[{}] float_interpretation=[{}]",
                    draw_sequence, captured ? "complete" : "incomplete_or_unavailable",
                    raw_words, float_values));
}

void GPULogger::LogSkyrim331FAnnotations(u64 draw_sequence, std::span<const u8> cb1,
                                         std::span<const u8> cb5) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }
    static constexpr std::array<u32, 4> first_stage_values{1176, 1200, 1216, 1240};
    std::array<u32, 4> cb1_words{};
    if (cb1.size() >= sizeof(cb1_words)) {
        std::memcpy(cb1_words.data(), cb1.data(), sizeof(cb1_words));
    }
    u32 matched = 0;
    for (u32 word : cb1_words) {
        matched += std::find(first_stage_values.begin(), first_stage_values.end(), word) != first_stage_values.end();
    }
    u32 loop_bound_bits = 0;
    float loop_bound = 0.0f;
    if (cb5.size() >= 488) {
        std::memcpy(&loop_bound_bits, cb5.data() + 484, sizeof(loop_bound_bits));
        std::memcpy(&loop_bound, cb5.data() + 484, sizeof(loop_bound));
    }
    u32 loop_trip_count = 0;
    if (!std::isnan(loop_bound) && loop_bound > 0.0f) {
        loop_trip_count = loop_bound >= 4.0f
                              ? 4U
                              : static_cast<u32>(std::ceil(loop_bound));
    }
    std::string offsets;
    for (u32 n = 0; n < loop_trip_count; ++n) {
        if (!offsets.empty()) {
            offsets += ";";
        }
        const u32 stride = 16 * n;
        offsets += fmt::format(
            "n{}:Ax={:#x},Ay={:#x},Az={:#x},Aw={:#x},"
            "Bx={:#x},By={:#x},Bz={:#x},Bw=not_read",
            n, 0x100 + stride, 0x104 + stride, 0x108 + stride, 0x10c + stride,
            0x170 + stride, 0x174 + stride, 0x178 + stride);
    }
    std::array<u32, 3> candle_raw{};
    std::array<float, 3> candle_float{};
    bool candle_ratio_candidate = false;
    float candle_green_ratio = 0.0f;
    float candle_blue_ratio = 0.0f;
    if (cb5.size() >= 92) {
        std::memcpy(candle_raw.data(), cb5.data() + 80, sizeof(candle_raw));
        std::memcpy(candle_float.data(), cb5.data() + 80, sizeof(candle_float));
        if (std::isfinite(candle_float[0]) && std::isfinite(candle_float[1]) &&
            std::isfinite(candle_float[2]) && candle_float[0] > 0.0f) {
            candle_green_ratio = candle_float[1] / candle_float[0];
            candle_blue_ratio = candle_float[2] / candle_float[0];
            candle_ratio_candidate =
                std::abs(candle_green_ratio - 0.804f) <= 0.025f &&
                std::abs(candle_blue_ratio - 0.463f) <= 0.025f;
        }
    }
    const std::span<const u8> cb5_vectors16_29 =
        cb5.size() >= 480 ? cb5.subspan(256, 224) : std::span<const u8>{};
    AppendSkyrimCaptureEvent(
        "331f_decode",
        fmt::format("draw_seq={} cb1_words=[{},{},{},{}] first_stage_slot_matches={} "
                    "second_stage_slot_values=[1304,1328,1344,1368] "
                    "second_stage_resolution=not_resolved "
                    "cb5_vectors16_29_bytes={} cb5_vectors16_29={} "
                    "cb5_vec30_y_raw={:#x} cb5_vec30_y_float={} shader_loop_trip_count={} "
                    "loop_offsets={} B_w=not_read "
                    "cb5_80_84_88_raw=[{:#x},{:#x},{:#x}] "
                    "cb5_80_84_88_float=[{},{},{}] "
                    "candle_ratio_candidate={} candle_green_ratio={} candle_blue_ratio={} "
                    "candle_positive_control=not_validated_without_known_candle_draw",
                    draw_sequence, cb1_words[0], cb1_words[1], cb1_words[2],
                    cb1_words[3], matched, cb5_vectors16_29.size(),
                    HexEncode(cb5_vectors16_29), loop_bound_bits, loop_bound,
                    loop_trip_count, offsets, candle_raw[0], candle_raw[1],
                    candle_raw[2], candle_float[0], candle_float[1], candle_float[2],
                    candle_ratio_candidate, candle_green_ratio, candle_blue_ratio));
}

void GPULogger::LogSkyrimConstantBufferBind(size_t stage, u32 index, u64 gpu_address,
                                            u32 size, u64 binding_generation,
                                            const std::array<u64, 6>& shader_hashes) {
    AppendSkyrimCaptureEvent(
        "cb_bind",
        fmt::format("stage={} slot={} gpu_va={:#x} bound_size={} binding_generation={} "
                    "shader_hashes=[{:#x},{:#x},{:#x},{:#x},{:#x},{:#x}]",
                    stage, index, gpu_address, size, binding_generation,
                    shader_hashes[0], shader_hashes[1], shader_hashes[2],
                    shader_hashes[3], shader_hashes[4], shader_hashes[5]));
}

void GPULogger::LogSkyrimRuntimeShader(u64 guest_shader_hash, const char* stage,
                                      std::span<const u8> runtime_bytes,
                                      const char* translator) {
    const std::string metadata = fmt::format(
        "guest_shader_hash={:#x} stage={} runtime_bytes={} runtime_sha256={} translator={}",
        guest_shader_hash, stage, runtime_bytes.size(), Sha256Hex(runtime_bytes), translator);
    AppendSkyrimCaptureEvent("runtime_shader", metadata);
    // The rolling window may begin after a shader was compiled; retain the exact
    // runtime identity/size/digest as a durable record in the session log too.
    WriteToLog(fmt::format("[SkyrimRuntimeShader] {}\n", metadata));
}

void GPULogger::LogVulkanCall(const std::string& call_name, const std::string& params,
                              int result) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (!track_vulkan_calls) {
        return;
    }

    // Only log all calls in Verbose or All mode
    if (current_level != LogLevel::Verbose && current_level != LogLevel::All) {
        // In Standard mode, only log important calls
        if (call_name.find("vkCmd") == std::string::npos &&
            call_name.find("vkCreate") == std::string::npos &&
            call_name.find("vkDestroy") == std::string::npos) {
            return;
        }
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto thread_id = static_cast<u32>(std::hash<std::thread::id>{}(std::this_thread::get_id()));

    // Add to ring buffer
    {
        std::lock_guard lock(ring_buffer_mutex);
        call_ring_buffer[ring_buffer_index] = {
            .timestamp = timestamp,
            .call_name = call_name,
            .parameters = params,
            .result = result,
            .thread_id = thread_id,
        };
        ring_buffer_index = (ring_buffer_index + 1) % ring_buffer_size;
        total_vulkan_calls++;
    }

    // Log to file
    const auto log_entry =
        fmt::format("[{}] [Vulkan] [Thread:{}] {}({}) -> {}\n", FormatTimestamp(timestamp),
                    thread_id, call_name, params, result);
    WriteToLog(log_entry);
}

void GPULogger::LogMemoryAllocation(uintptr_t memory, u64 size, u32 memory_flags) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (!track_memory) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const bool is_device_local = (memory_flags & 0x1) != 0;  // VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT
    const bool is_host_visible = (memory_flags & 0x2) != 0;  // VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT

    {
        std::lock_guard lock(memory_mutex);
        memory_allocations[memory] = {
            .memory_handle = memory,
            .size = size,
            .memory_flags = memory_flags,
            .timestamp = timestamp,
            .is_device_local = is_device_local,
            .is_host_visible = is_host_visible,
        };

        total_allocations++;
        current_allocated_bytes += size;
        if (current_allocated_bytes > peak_allocated_bytes) {
            peak_allocated_bytes = current_allocated_bytes;
        }
    }

    const auto log_entry = fmt::format(
        "[{}] [Memory] Allocated {} at {:#x} (Device:{}, Host:{})\n", FormatTimestamp(timestamp),
        FormatMemorySize(size), memory, is_device_local ? "Yes" : "No",
        is_host_visible ? "Yes" : "No");
    WriteToLog(log_entry);
}

void GPULogger::LogMemoryDeallocation(uintptr_t memory) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (!track_memory) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    u64 size = 0;
    {
        std::lock_guard lock(memory_mutex);
        auto it = memory_allocations.find(memory);
        if (it != memory_allocations.end()) {
            size = it->second.size;
            current_allocated_bytes -= size;
            memory_allocations.erase(it);
            total_deallocations++;
        }
    }

    if (size > 0) {
        const auto log_entry =
            fmt::format("[{}] [Memory] Deallocated {} at {:#x}\n", FormatTimestamp(timestamp),
                        FormatMemorySize(size), memory);
        WriteToLog(log_entry);
    }
}

void GPULogger::LogShaderCompilation(const std::string& shader_name,
                                     const std::string& shader_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry = fmt::format("[{}] [Shader] Compiled: {} ({})\n",
                                       FormatTimestamp(timestamp), shader_name, shader_info);
    WriteToLog(log_entry);
}

bool IsActive() noexcept {
    return Settings::values.gpu_log_level.GetValue() != Settings::GpuLogLevel::Off;
}

void DumpSpirvShader(u64 shader_hash, std::span<const u32> spirv_code) {
    if (spirv_code.empty()) {
        return;
    }

    using namespace Common::FS;
    const auto& dump_dir = GetEdenPath(EdenPath::DumpDir);

    // Ensure DumpDir exists once. CreateDir is idempotent, so guarded to skip the syscall.
    static std::once_flag dump_dir_flag;
    std::call_once(dump_dir_flag, [&dump_dir]() {
        [[maybe_unused]] const bool created = CreateDir(dump_dir);
    });

    const auto shader_path = dump_dir / fmt::format("{:016x}_{:016x}.spv",
                                                    Settings::GetCurrentProgramID(), shader_hash);
    Common::FS::IOFile shader_file(shader_path, FileAccessMode::Write, FileType::BinaryFile);
    if (!shader_file.IsOpen()) {
        LOG_WARNING(Render_Vulkan, "[Shader Dump] Failed to open {}", shader_path.string());
        return;
    }
    static_cast<void>(shader_file.WriteSpan(spirv_code));
}


void GPULogger::LogSkyrimConstantBuffer(size_t stage, u32 index, u64 gpu_address, u32 size,
                                        std::span<const u8> data, bool read_ok,
                                        const std::array<u64, 6>& shader_hashes) {
    if (!GPU::Logging::IsActive() ||
        (index != 1 && index != 3 && index != 4 && index != 5 && index != 14 && index != 15)) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::string entry = fmt::format(
        "[{}] [SkyrimCB] wall_ms={} stage={} slot={} gpu_va={:#x} size={} read={} "
        "shader_hashes=[{:#x},{:#x},{:#x},{:#x},{:#x},{:#x}] data=",
        FormatTimestamp(mono), wall, stage, index, gpu_address, size,
        read_ok ? "attempted" : "skipped", shader_hashes[0], shader_hashes[1],
        shader_hashes[2], shader_hashes[3], shader_hashes[4], shader_hashes[5]);
    if (read_ok) {
        constexpr char hex[] = "0123456789abcdef";
        for (const u8 byte : data) {
            entry.push_back(hex[byte >> 4]);
            entry.push_back(hex[byte & 0x0f]);
        }
    }
    entry.push_back('\n');
    WriteToLog(entry);
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimConstantBufferSnapshot(
    u64 draw_sequence, size_t stage, u32 index, u64 gpu_address, u32 bound_size,
    u32 capture_size, u64 binding_generation, std::span<const u8> data, bool read_ok) {
    if (!GPU::Logging::IsActive()) {
        return;
    }

    const u64 content_hash = read_ok ? FnvHash(data) : 0;
    const std::string payload_id =
        fmt::format("bytes={}:content_hash={:#x}", read_ok ? data.size() : 0, content_hash);
    AppendSkyrimCaptureEvent(
        "cb",
        fmt::format("draw_seq={} stage={} slot={} gpu_va={:#x} bound_size={} "
                    "capture_size={} binding_generation={} read={} payload_bytes={} "
                    "payload_hash={:#x} payload_id={}",
                    draw_sequence, stage, index, gpu_address, bound_size, capture_size,
                    binding_generation,
                    read_ok ? "read_attempted_no_status_return" : "read_skipped",
                    read_ok ? data.size() : 0, content_hash, payload_id));
    if (read_ok) {
        AppendSkyrimCaptureEvent(
            "payload",
            fmt::format("payload_id={} bytes={} data={}", payload_id, data.size(),
                        HexEncode(data)),
            payload_id);
    }
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimComputeConstantBuffer(u64 shader_hash, u32 index,
                                               u64 gpu_address, u32 size,
                                               std::span<const u8> data, bool read_ok) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::string entry = fmt::format(
        "[{}] [SkyrimComputeCB] wall_ms={} shader={:#x} slot={} gpu_va={:#x} size={} read={} data=",
        FormatTimestamp(mono), wall, shader_hash, index, gpu_address, size,
        read_ok ? "attempted" : "skipped");
    if (read_ok) {
        constexpr char hex[] = "0123456789abcdef";
        for (const u8 byte : data) {
            entry.push_back(hex[byte >> 4]);
            entry.push_back(hex[byte & 0x0f]);
        }
    }
    entry.push_back('\n');
    WriteToLog(entry);
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimComputeResource(u64 shader_hash, const char* kind, u32 binding,
                                         u32 cbuf_index, u32 cbuf_offset, u32 count,
                                         bool is_written) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format(
        "[{}] [SkyrimComputeResource] wall_ms={} shader={:#x} kind={} binding={} "
        "cbuf={} offset={} count={} written={}\n",
        FormatTimestamp(mono), wall, shader_hash, kind, binding, cbuf_index, cbuf_offset,
        count, is_written));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimComputeDispatch(u64 shader_hash, u32 group_x, u32 group_y,
                                         u32 group_z) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format(
        "[{}] [SkyrimCompute] wall_ms={} shader={:#x} groups={}x{}x{}\n",
        FormatTimestamp(mono), wall, shader_hash, group_x, group_y, group_z));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimRenderPass(const std::string& attachment_info) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    AppendSkyrimCaptureEvent("attachment", attachment_info);
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimGraphicsResource(
    u64 scheduler_tick, u64 draw_sequence, u32 stage, const char* kind, u32 binding, u32 element,
    u32 cbuf_index, u32 cbuf_offset, u32 guest_handle, u64 gpu_addr,
    uintptr_t vk_image, uintptr_t vk_image_view, u32 buffer_size, u32 pixel_format,
    u32 view_type, u32 descriptor_format, u32 width, u32 height, u32 depth, s32 base_mip, s32 mip_count,
    s32 base_layer, s32 layer_count, u32 view_flags, u64 invalidation_tick,
    u64 modification_tick, bool is_read, bool is_written, bool is_rescaled) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    AppendSkyrimCaptureEvent(
        "resource",
        fmt::format("tick={} draw_seq={} stage={} kind={} binding={} element={} "
                    "cbuf={} offset={} guest_handle={:#x} gpu_va={:#x} vk_image={:#x} "
                    "vk_view={:#x} buffer_size={} pixel_format={} view_type={} "
                    "descriptor_format={} extent={}x{}x{} mips={}+{} layers={}+{} "
                    "flags={:#x} invalidation_tick={} modification_tick={} read={} written={} "
                    "is_rescaled={}",
                    scheduler_tick, draw_sequence, stage, kind, binding, element,
                    cbuf_index, cbuf_offset, guest_handle, gpu_addr, vk_image, vk_image_view,
                    buffer_size, pixel_format, view_type, descriptor_format, width, height,
                    depth, base_mip, mip_count, base_layer, layer_count, view_flags,
                    invalidation_tick, modification_tick, is_read, is_written, is_rescaled));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimDraw(u64 draw_sequence, const std::string& draw_info,
                              const std::array<u64, 6>& shader_hashes) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    AppendSkyrimCaptureEvent(
        "draw",
        fmt::format("draw_seq={} {} shader_hashes=[{:#x},{:#x},{:#x},{:#x},{:#x},{:#x}]",
                    draw_sequence, draw_info, shader_hashes[0], shader_hashes[1],
                    shader_hashes[2], shader_hashes[3], shader_hashes[4], shader_hashes[5]));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimBufferAccess(const char* kind, u64 buffer_cpu_addr,
                                      uintptr_t vk_buffer, u64 device_address, u64 offset,
                                      u64 size, bool is_written, u64 scheduler_tick) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format(
        "[{}] [SkyrimBufferAccess] wall_ms={} kind={} buffer_cpu_addr={:#x} vk_buffer={:#x} "
        "device_addr={:#x} offset={} size={} access={} scheduler_tick={}\n",
        FormatTimestamp(mono), wall, kind, buffer_cpu_addr, vk_buffer, device_address,
        offset, size, is_written ? "write" : "read", scheduler_tick));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimQueueSubmit(u64 tick, int result) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    AppendSkyrimCaptureEvent("queue_submit",
                             fmt::format("tick={} vk_result={}", tick, result));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimGpuComplete(u64 tick, const char* source) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    AppendSkyrimCaptureEvent("gpu_complete",
                             fmt::format("tick={} source={}", tick, source));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::FlushSkyrimCaptureIfNeeded() {
    if ((skyrim_capture_event_count.load(std::memory_order_relaxed) % 32) != 0) {
        return;
    }
    std::lock_guard lock(file_mutex);
    if (gpu_log_file && gpu_log_file->IsOpen()) {
        gpu_log_file->Flush();
    }
}

void GPULogger::LogPipelineStateChange(const std::string& state_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    {
        std::lock_guard lock(state_mutex);
        stored_pipeline_state = state_info;
    }

    // Exact 331f/d51 pipeline-key joins are capture evidence, not optional verbose
    // API diagnostics, so preserve them at every active GPU log level.
    if (state_info.find("pipeline_key_hash=") != std::string::npos &&
        (state_info.find("0xd51dd8e22a73bdd4") != std::string::npos ||
         state_info.find("0x331f0de4dc79b7ba") != std::string::npos)) {
        AppendSkyrimCaptureEvent("pipeline", state_info);
        return;
    }
    if (current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    WriteToLog(fmt::format("[{}] [Pipeline] State change: {}\\n",
                           FormatTimestamp(timestamp), state_info));
}

void GPULogger::LogDriverDebugInfo(const std::string& debug_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    // Store driver debug info for crash dumps
    {
        std::lock_guard lock(state_mutex);
        stored_driver_debug_info = debug_info;
    }

    if (!capture_driver_debug) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry =
        fmt::format("[{}] [Driver] {}\n", FormatTimestamp(timestamp), debug_info);
    WriteToLog(log_entry);
}

void GPULogger::LogExtensionUsage(const std::string& extension_name, const std::string& function_name) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    bool is_first_use = false;
    {
        std::lock_guard lock(extension_mutex);
        auto [iter, inserted] = used_extensions.insert(extension_name);
        is_first_use = inserted;
    }

    if (is_first_use) {
        const auto log_entry = fmt::format("[{}] [Extension] First use of {} in {}\n",
            FormatTimestamp(timestamp), extension_name, function_name);
        WriteToLog(log_entry);
        LOG_INFO(Render_Vulkan, "[GPU Logging] First use of extension {} in {}",
                 extension_name, function_name);
    } else if (current_level >= LogLevel::Verbose) {
        const auto log_entry = fmt::format("[{}] [Extension] {} used in {}\n",
            FormatTimestamp(timestamp), extension_name, function_name);
        WriteToLog(log_entry);
    }
}

void GPULogger::LogRenderPassBegin(const std::string& render_pass_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (!track_vulkan_calls && current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry = fmt::format("[{}] [RenderPass] Begin: {}\n",
        FormatTimestamp(timestamp), render_pass_info);
    WriteToLog(log_entry);
}

void GPULogger::LogRenderPassEnd() {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (!track_vulkan_calls && current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry = fmt::format("[{}] [RenderPass] End\n", FormatTimestamp(timestamp));
    WriteToLog(log_entry);
}

void GPULogger::LogPipelineBind(bool is_compute, const std::string& pipeline_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (!track_vulkan_calls && current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const char* pipeline_type = is_compute ? "Compute" : "Graphics";
    const auto log_entry = fmt::format("[{}] [Pipeline] Bind {} pipeline: {}\n",
        FormatTimestamp(timestamp), pipeline_type, pipeline_info);
    WriteToLog(log_entry);
}

void GPULogger::LogDescriptorSetBind(const std::string& descriptor_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry = fmt::format("[{}] [Descriptor] Bind: {}\n",
        FormatTimestamp(timestamp), descriptor_info);
    WriteToLog(log_entry);
}

void GPULogger::LogPipelineBarrier(const std::string& barrier_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry = fmt::format("[{}] [Barrier] {}\n",
        FormatTimestamp(timestamp), barrier_info);
    WriteToLog(log_entry);
}

void GPULogger::LogImageOperation(const std::string& operation, const std::string& image_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (!track_vulkan_calls && current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry = fmt::format("[{}] [Image] {}: {}\n",
        FormatTimestamp(timestamp), operation, image_info);
    WriteToLog(log_entry);
}

void GPULogger::LogClearOperation(const std::string& clear_info) {
    if (!initialized || current_level == LogLevel::Off) {
        return;
    }

    if (!track_vulkan_calls && current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry = fmt::format("[{}] [Clear] {}\n",
        FormatTimestamp(timestamp), clear_info);
    WriteToLog(log_entry);
}

GPUStateSnapshot GPULogger::GetCurrentSnapshot() {
    GPUStateSnapshot snapshot;
    snapshot.timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    snapshot.driver_type = detected_driver;

    // Capture recent Vulkan calls
    {
        std::lock_guard lock(ring_buffer_mutex);
        snapshot.recent_calls.reserve(ring_buffer_size);

        // Copy from current position to end
        for (size_t i = ring_buffer_index; i < ring_buffer_size; ++i) {
            if (!call_ring_buffer[i].call_name.empty()) {
                snapshot.recent_calls.push_back(call_ring_buffer[i]);
            }
        }

        // Copy from beginning to current position
        for (size_t i = 0; i < ring_buffer_index; ++i) {
            if (!call_ring_buffer[i].call_name.empty()) {
                snapshot.recent_calls.push_back(call_ring_buffer[i]);
            }
        }
    }

    // Capture memory status
    {
        std::lock_guard lock(memory_mutex);
        snapshot.memory_status = fmt::format(
            "Total Allocations: {}\n"
            "Current Usage: {}\n"
            "Peak Usage: {}\n"
            "Active Allocations: {}\n",
            total_allocations, FormatMemorySize(current_allocated_bytes),
            FormatMemorySize(peak_allocated_bytes), memory_allocations.size());
    }

    // Capture stored pipeline and driver debug info
    {
        std::lock_guard lock(state_mutex);
        snapshot.pipeline_state = stored_pipeline_state.empty() ?
            "No pipeline state logged yet" : stored_pipeline_state;
        snapshot.driver_debug_info = stored_driver_debug_info.empty() ?
            "No driver debug info logged yet" : stored_driver_debug_info;
    }

    return snapshot;
}

void GPULogger::DumpStateToFile(const std::string& crash_reason) {
    using namespace Common::FS;
    const auto& log_dir = GetEdenPath(EdenPath::LogDir);
    const auto crashes_dir = log_dir / "gpu_crashes";
    [[maybe_unused]] const bool crashes_dir_created = CreateDir(crashes_dir);

    // Generate crash dump filename with timestamp
    const auto now = std::chrono::system_clock::now();
    const auto timestamp = std::chrono::duration_cast<std::chrono::seconds>(
        now.time_since_epoch()).count();
    const auto crash_dump_path = crashes_dir / fmt::format("crash_{}.gpu-dump", timestamp);

    auto crash_file =
        std::make_unique<Common::FS::IOFile>(crash_dump_path, FileAccessMode::Write, FileType::TextFile);

    if (!crash_file->IsOpen()) {
        LOG_ERROR(Render_Vulkan, "[GPU Logging] Failed to create crash dump file");
        return;
    }

    auto snapshot = GetCurrentSnapshot();

    const char* driver_name = "Unknown";
    switch (snapshot.driver_type) {
    case DriverType::Turnip:
        driver_name = "Turnip (Mesa Freedreno)";
        break;
    case DriverType::Qualcomm:
        driver_name = "Qualcomm Proprietary";
        break;
    default:
        driver_name = "Unknown";
        break;
    }

    // Write crash dump header
    const auto header = fmt::format(
        "=== GPU CRASH DUMP ===\n"
        "Timestamp: {}\n"
        "Reason: {}\n"
        "Driver: {}\n"
        "\n",
        FormatTimestamp(snapshot.timestamp), crash_reason, driver_name);
    static_cast<void>(crash_file->WriteString(header));

    // Write recent Vulkan calls
    static_cast<void>(crash_file->WriteString(fmt::format("=== RECENT VULKAN API CALLS (Last {}) ===\n",
                                        snapshot.recent_calls.size())));
    for (const auto& call : snapshot.recent_calls) {
        const auto call_str =
            fmt::format("[{}] [Thread:{}] {}({}) -> {}\n", FormatTimestamp(call.timestamp),
                        call.thread_id, call.call_name, call.parameters, call.result);
        static_cast<void>(crash_file->WriteString(call_str));
    }
    static_cast<void>(crash_file->WriteString("\n"));

    // Write memory status
    static_cast<void>(crash_file->WriteString("=== MEMORY STATUS ===\n"));
    static_cast<void>(crash_file->WriteString(snapshot.memory_status));
    static_cast<void>(crash_file->WriteString("\n"));

    // Write pipeline state
    static_cast<void>(crash_file->WriteString("=== PIPELINE STATE ===\n"));
    static_cast<void>(crash_file->WriteString(snapshot.pipeline_state));
    static_cast<void>(crash_file->WriteString("\n"));

    // Write driver debug info
    static_cast<void>(crash_file->WriteString("=== DRIVER DEBUG INFO ===\n"));
    static_cast<void>(crash_file->WriteString(snapshot.driver_debug_info));
    static_cast<void>(crash_file->WriteString("\n"));

    crash_file->Flush();
    crash_file->Close();

    LOG_CRITICAL(Render_Vulkan, "[GPU Logging] Crash dump written to: {}",
                 crash_dump_path.string());
}

void GPULogger::SetLogLevel(LogLevel level) {
    current_level = level;
}

void GPULogger::EnableVulkanCallTracking(bool enabled) {
    track_vulkan_calls = enabled;
}

void GPULogger::EnableMemoryTracking(bool enabled) {
    track_memory = enabled;
}

void GPULogger::EnableDriverDebugInfo(bool enabled) {
    capture_driver_debug = enabled;
}

void GPULogger::SetRingBufferSize(size_t entries) {
    std::lock_guard lock(ring_buffer_mutex);
    ring_buffer_size = entries;
    call_ring_buffer.resize(entries);
    ring_buffer_index = 0;
}

LogLevel GPULogger::GetLogLevel() const {
    return current_level;
}

DriverType GPULogger::GetDriverType() const {
    return detected_driver;
}

std::string GPULogger::GetStatistics() const {
    std::lock_guard lock(memory_mutex);
    return fmt::format(
        "Vulkan Calls: {}, Allocations: {}, Deallocations: {}, "
        "Current Memory: {}, Peak Memory: {}",
        total_vulkan_calls, total_allocations, total_deallocations,
        FormatMemorySize(current_allocated_bytes), FormatMemorySize(peak_allocated_bytes));
}

bool GPULogger::IsInitialized() const {
    return initialized;
}

void GPULogger::WriteToLog(const std::string& message) {
    if (!gpu_log_file || !gpu_log_file->IsOpen()) {
        return;
    }

    std::lock_guard lock(file_mutex);
    bytes_written += gpu_log_file->WriteString(message);

    // Flush on errors or if we've written a lot
    using namespace Common::Literals;
    if (bytes_written % (1_MiB) == 0) {
        gpu_log_file->Flush();
    }
}

std::string GPULogger::FormatTimestamp(std::chrono::microseconds timestamp) const {
    const auto seconds = timestamp.count() / 1000000;
    const auto microseconds = timestamp.count() % 1000000;
    return fmt::format("{:4d}.{:06d}", seconds, microseconds);
}

std::string GPULogger::FormatMemorySize(u64 bytes) const {
    using namespace Common::Literals;
    if (bytes >= 1_GiB) {
        return fmt::format("{:.2f} GiB", static_cast<double>(bytes) / (1_GiB));
    } else if (bytes >= 1_MiB) {
        return fmt::format("{:.2f} MiB", static_cast<double>(bytes) / (1_MiB));
    } else if (bytes >= 1_KiB) {
        return fmt::format("{:.2f} KiB", static_cast<double>(bytes) / (1_KiB));
    } else {
        return fmt::format("{} B", bytes);
    }
}

} // namespace GPU::Logging
