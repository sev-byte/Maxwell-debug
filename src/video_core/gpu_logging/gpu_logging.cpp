// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "video_core/gpu_logging/gpu_logging.h"

#include <fmt/format.h>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <cstring>

#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/literals.h"
#include "common/logging.h"
#include "common/settings.h"

namespace GPU::Logging {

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

    u64 content_hash = 14695981039346656037ULL;
    if (read_ok) {
        for (const u8 byte : data) {
            content_hash ^= byte;
            content_hash *= 1099511628211ULL;
        }
    }

    const std::string payload_id = fmt::format(
        "stage={}:slot={}:gpu_va={:#x}:bound={}:capture={}:bind_gen={}:hash={:#x}",
        stage, index, gpu_address, bound_size, capture_size, binding_generation, content_hash);
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    const u64 frame_id = CurrentSkyrimCaptureFrame();
    WriteToLog(fmt::format(
        "[{}] [SkyrimCBDraw] wall_ms={} frame_id={} draw_seq={} stage={} slot={} gpu_va={:#x} "
        "bound_size={} capture_size={} binding_generation={} read={} payload_hash={:#x} "
        "payload_id={}\n",
        FormatTimestamp(mono), wall, frame_id, draw_sequence, stage, index, gpu_address,
        bound_size, capture_size, binding_generation, read_ok ? "attempted" : "skipped",
        content_hash, payload_id));

    bool write_payload = false;
    if (read_ok) {
        static std::mutex payload_mutex;
        static std::unordered_set<std::string> emitted_payloads;
        std::scoped_lock lock{payload_mutex};
        write_payload = emitted_payloads.insert(payload_id).second;
    }
    if (write_payload) {
        std::string payload_entry = fmt::format(
            "[{}] [SkyrimCBPayload] payload_id={} bytes=",
            FormatTimestamp(mono), payload_id);
        constexpr char hex[] = "0123456789abcdef";
        for (const u8 byte : data) {
            payload_entry.push_back(hex[byte >> 4]);
            payload_entry.push_back(hex[byte & 0x0f]);
        }
        payload_entry.push_back('\n');
        WriteToLog(payload_entry);
    }
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimCB2HandleWord(
    u64 draw_sequence, size_t stage, u64 gpu_address, u32 offset, u32 raw_word) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format(
        "[{}] [SkyrimCB2Handle] wall_ms={} frame_id={} draw_seq={} stage={} "
        "gpu_va={:#x} offset={:#x} raw_word={:#010x}\n",
        FormatTimestamp(mono), wall, CurrentSkyrimCaptureFrame(), draw_sequence, stage,
        gpu_address, offset, raw_word));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrim331fCB5DerivedSlots(
    u64 draw_sequence, u64 gpu_address, u32 bound_size, std::span<const u8> data) {
    if (!GPU::Logging::IsActive()) {
        return;
    }

    // CB5[30].y is the raw float loop bound at byte offset 0x1E4.
    constexpr u32 BOUND_OFFSET = 0x1E4;
    constexpr u32 VECTOR_A_BASE = 0x100;
    constexpr u32 VECTOR_B_BASE = 0x170;
    if (bound_size < 0x1E8 || data.size() < 0x1E8) {
        const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch());
        WriteToLog(fmt::format(
            "[{}] [Skyrim331fCB5] frame_id={} draw_seq={} gpu_va={:#x} "
            "bound_size={} parse=skipped reason=CB5_range_short\n",
            FormatTimestamp(mono), CurrentSkyrimCaptureFrame(), draw_sequence,
            gpu_address, bound_size));
        FlushSkyrimCaptureIfNeeded();
        return;
    }

    const auto read_u32 = [&data](u32 offset) -> u32 {
        return static_cast<u32>(data[offset]) |
               (static_cast<u32>(data[offset + 1]) << 8) |
               (static_cast<u32>(data[offset + 2]) << 16) |
               (static_cast<u32>(data[offset + 3]) << 24);
    };
    const u32 bound_bits = read_u32(BOUND_OFFSET);
    f32 bound_value{};
    std::memcpy(&bound_value, &bound_bits, sizeof(bound_value));

    u32 iteration_count = 0;
    if (!std::isnan(bound_value) && bound_value > 0.0f) {
        iteration_count = bound_value >= 4.0f
            ? 4U
            : static_cast<u32>(std::ceil(bound_value));
    }

    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format(
        "[{}] [Skyrim331fCB5] wall_ms={} frame_id={} draw_seq={} gpu_va={:#x} "
        "bound_size={} bound_offset={:#x} bound_bits={:#010x} bound_is_nan={} "
        "iteration_count={} vector_stride=16 raw_vectors_16_29={:#x}..{:#x}\n",
        FormatTimestamp(mono), wall, CurrentSkyrimCaptureFrame(), draw_sequence,
        gpu_address, bound_size, BOUND_OFFSET, bound_bits, std::isnan(bound_value),
        iteration_count, VECTOR_A_BASE, 0x1DF));

    for (u32 n = 0; n < iteration_count; ++n) {
        const u32 a_offset = VECTOR_A_BASE + 16 * n;
        const u32 b_offset = VECTOR_B_BASE + 16 * n;
        const u32 a0 = read_u32(a_offset);
        const u32 a1 = read_u32(a_offset + 4);
        const u32 a2 = read_u32(a_offset + 8);
        const u32 a3 = read_u32(a_offset + 12);
        const u32 b0 = read_u32(b_offset);
        const u32 b1 = read_u32(b_offset + 4);
        const u32 b2 = read_u32(b_offset + 8);
        WriteToLog(fmt::format(
            "[{}] [Skyrim331fCB5Slot] frame_id={} draw_seq={} n={} "
            "A_vector={} A_byte_offset={:#x} A_words_xyzw=[{:#010x},{:#010x},{:#010x},{:#010x}] "
            "B_vector={} B_byte_offset={:#x} B_words_xyz=[{:#010x},{:#010x},{:#010x}]\n",
            FormatTimestamp(mono), CurrentSkyrimCaptureFrame(), draw_sequence, n,
            16 + n, a_offset, a0, a1, a2, a3, 23 + n, b_offset, b0, b1, b2));
    }
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::AdvanceSkyrimCaptureFrame() noexcept {
    skyrim_capture_frame_id.fetch_add(1, std::memory_order_relaxed);
}

u64 GPULogger::CurrentSkyrimCaptureFrame() const noexcept {
    return skyrim_capture_frame_id.load(std::memory_order_relaxed);
}

void GPULogger::LogSkyrimCaptureMark() {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const u64 frame_id = CurrentSkyrimCaptureFrame();
    const u64 mark_id = skyrim_capture_mark_id.fetch_add(1, std::memory_order_relaxed) + 1;
    const u64 last_draw_sequence =
        skyrim_last_draw_sequence.load(std::memory_order_relaxed);
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format(
        "[{}] [SkyrimMark] wall_ms={} mark_id={} frame_id={} last_draw_seq={}\n",
        FormatTimestamp(mono), wall, mark_id, frame_id, last_draw_sequence));
    // A user mark is a session boundary; persist it immediately rather than
    // waiting for the periodic 32-event flush threshold.
    std::lock_guard lock(file_mutex);
    if (gpu_log_file && gpu_log_file->IsOpen()) {
        gpu_log_file->Flush();
    }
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
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format("[{}] [SkyrimAttachment] wall_ms={} {}\\n",
                           FormatTimestamp(mono), wall, attachment_info));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimGraphicsResource(
    u64 scheduler_tick, u64 draw_sequence, u32 stage, const char* kind, u32 binding, u32 element,
    u32 cbuf_index, u32 cbuf_offset, u32 guest_handle, u64 gpu_addr,
    uintptr_t vk_image, uintptr_t vk_image_view, u32 buffer_size, u32 pixel_format,
    u32 view_type, u32 descriptor_format, u32 width, u32 height, u32 depth, s32 base_mip, s32 mip_count,
    s32 base_layer, s32 layer_count, u32 view_flags, u64 invalidation_tick,
    u64 modification_tick, bool is_read, bool is_written) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format(
        "[{}] [SkyrimGraphicsResource] wall_ms={} frame_id={} tick={} draw_seq={} stage={} kind={} binding={} element={} "
        "cbuf={} offset={} guest_handle={:#x} gpu_va={:#x} vk_image={:#x} vk_view={:#x} "
        "buffer_size={} pixel_format={} view_type={} descriptor_format={} extent={}x{}x{} "
        "mips={}+{} layers={}+{} flags={:#x} invalidation_tick={} modification_tick={} "
        "read={} written={}\n",
        FormatTimestamp(mono), wall, CurrentSkyrimCaptureFrame(), scheduler_tick, draw_sequence,
        stage, kind, binding, element,
        cbuf_index, cbuf_offset, guest_handle, gpu_addr, vk_image, vk_image_view,
        buffer_size, pixel_format, view_type, descriptor_format, width, height, depth, base_mip, mip_count,
        base_layer, layer_count, view_flags, invalidation_tick, modification_tick,
        is_read, is_written));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimDraw(u64 draw_sequence, const std::string& draw_info,
                              const std::array<u64, 6>& shader_hashes) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    skyrim_last_draw_sequence.store(draw_sequence, std::memory_order_relaxed);
    WriteToLog(fmt::format(
        "[{}] [SkyrimDraw] wall_ms={} frame_id={} draw_seq={} {} shader_hashes=[{:#x},{:#x},{:#x},{:#x},{:#x},{:#x}]\n",
        FormatTimestamp(mono), wall, CurrentSkyrimCaptureFrame(), draw_sequence, draw_info,
        shader_hashes[0], shader_hashes[1],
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
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format("[{}] [SkyrimQueueSubmit] wall_ms={} tick={} vk_result={}\n",
                           FormatTimestamp(mono), wall, tick, result));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::LogSkyrimGpuComplete(u64 tick, const char* source) {
    if (!GPU::Logging::IsActive()) {
        return;
    }
    const auto mono = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());
    const auto wall = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    WriteToLog(fmt::format("[{}] [SkyrimGpuComplete] wall_ms={} tick={} source={}\n",
                           FormatTimestamp(mono), wall, tick, source));
    FlushSkyrimCaptureIfNeeded();
}

void GPULogger::FlushSkyrimCaptureIfNeeded() {
    if ((++skyrim_capture_event_count % 32) != 0) {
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

    // Store pipeline state for crash dumps
    {
        std::lock_guard lock(state_mutex);
        stored_pipeline_state = state_info;
    }

    if (current_level < LogLevel::Verbose) {
        return;
    }

    const auto timestamp = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch());

    const auto log_entry =
        fmt::format("[{}] [Pipeline] State change: {}\n", FormatTimestamp(timestamp), state_info);
    WriteToLog(log_entry);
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
