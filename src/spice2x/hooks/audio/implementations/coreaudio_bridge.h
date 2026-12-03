#pragma once

#include <atomic>
#include <optional>
#include <thread>
#include <vector>

#include <windows.h>
#include <audioclient.h>
#include <ksmedia.h>

#include "backend.h"
#include "coreaudio_shm.h"

struct CoreAudioBridgeBackend final : AudioBackend {
    ~CoreAudioBridgeBackend() final;

    const WAVEFORMATEXTENSIBLE &format() const noexcept override;

    HRESULT on_initialize(
        AUDCLNT_SHAREMODE *ShareMode,
        DWORD *StreamFlags,
        REFERENCE_TIME *hnsBufferDuration,
        REFERENCE_TIME *hnsPeriodicity,
        const WAVEFORMATEX *pFormat,
        LPCGUID AudioSessionGuid) override;

    HRESULT on_get_buffer_size(uint32_t *buffer_frames) override;
    HRESULT on_get_stream_latency(REFERENCE_TIME *latency) override;
    HRESULT on_get_current_padding(std::optional<uint32_t> &padding_frames) override;
    HRESULT on_is_format_supported(
        AUDCLNT_SHAREMODE *ShareMode,
        const WAVEFORMATEX *pFormat,
        WAVEFORMATEX **ppClosestMatch) override;
    HRESULT on_get_mix_format(WAVEFORMATEX **pp_device_format) override;
    HRESULT on_get_device_period(
        REFERENCE_TIME *default_device_period,
        REFERENCE_TIME *minimum_device_period) override;
    HRESULT on_start() override;
    HRESULT on_stop() override;
    HRESULT on_set_event_handle(HANDLE *event_handle) override;
    HRESULT on_get_buffer(uint32_t num_frames_requested, BYTE **ppData) override;
    HRESULT on_release_buffer(uint32_t num_frames_written, DWORD dwFlags) override;

private:
    bool ensure_shm_mapped();
    void close_shm();
    void pace_loop();

    WAVEFORMATEXTENSIBLE format_ {};
    uint32_t buffer_frames = 0;
    REFERENCE_TIME period_reftime = 100000; // 10 ms default
    HANDLE relay_handle = nullptr;

    HANDLE shm_file = INVALID_HANDLE_VALUE;
    HANDLE shm_mapping = nullptr;
    SpiceAudioShmHeader *shm_header = nullptr;

    std::vector<BYTE> scratch;
    std::vector<float> float_scratch;
    std::thread pacing_thread;
    std::atomic<bool> running { false };
};
