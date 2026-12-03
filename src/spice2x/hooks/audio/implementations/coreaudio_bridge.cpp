#include "coreaudio_bridge.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "hooks/audio/backends/wasapi/defs.h"
#include "hooks/audio/backends/wasapi/util.h"
#include "hooks/audio/util.h"
#include "util/logging.h"
#include "util/precise_timer.h"

namespace {
    constexpr const char *DEFAULT_SHM_WIN_PATH = "Z:\\tmp\\spiceonapple-audio.shm";

    bool is_supported_pcm_or_float(const WAVEFORMATEX *fmt) noexcept {
        if (!fmt) {
            return false;
        }
        if (fmt->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
            return fmt->wBitsPerSample == 32;
        }
        if (fmt->wFormatTag == WAVE_FORMAT_PCM) {
            return fmt->wBitsPerSample == 16 || fmt->wBitsPerSample == 24 || fmt->wBitsPerSample == 32;
        }
        if (fmt->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            const auto *ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE *>(fmt);
            if (ext->SubFormat == GUID_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) {
                return fmt->wBitsPerSample == 32;
            }
            if (ext->SubFormat == GUID_KSDATAFORMAT_SUBTYPE_PCM) {
                return fmt->wBitsPerSample == 16 || fmt->wBitsPerSample == 24 || fmt->wBitsPerSample == 32;
            }
        }
        return false;
    }
}

CoreAudioBridgeBackend::~CoreAudioBridgeBackend() {
    this->on_stop();
    this->close_shm();
}

bool CoreAudioBridgeBackend::ensure_shm_mapped() {
    if (this->shm_header && spice_shm_is_valid(this->shm_header)) {
        return true;
    }
    this->close_shm();

    const char *env_path = std::getenv("SPICE_COREAUDIO_SHM");
    const char *win_path = (env_path && env_path[0] != '\0') ? env_path : DEFAULT_SHM_WIN_PATH;

    this->shm_file = CreateFileA(
        win_path,
        GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    if (this->shm_file == INVALID_HANDLE_VALUE) {
        log_warning("audio::coreaudio", "failed to open shared audio file '{}', err={}", win_path, GetLastError());
        return false;
    }

    this->shm_mapping = CreateFileMappingA(
        this->shm_file,
        nullptr,
        PAGE_READWRITE,
        0,
        0,
        nullptr);

    if (!this->shm_mapping) {
        log_warning("audio::coreaudio", "CreateFileMappingA failed for '{}', err={}", win_path, GetLastError());
        this->close_shm();
        return false;
    }

    void *view = MapViewOfFile(this->shm_mapping, FILE_MAP_ALL_ACCESS, 0, 0, 0);
    if (!view) {
        log_warning("audio::coreaudio", "MapViewOfFile failed for '{}', err={}", win_path, GetLastError());
        this->close_shm();
        return false;
    }

    auto *hdr = reinterpret_cast<SpiceAudioShmHeader *>(view);
    if (!spice_shm_is_valid(hdr)) {
        log_warning(
            "audio::coreaudio",
            "invalid shared audio header in '{}' (magic={:#010x}, version={})",
            win_path,
            hdr->magic,
            hdr->version);
        UnmapViewOfFile(view);
        this->close_shm();
        return false;
    }

    this->shm_header = hdr;
    log_info(
        "audio::coreaudio",
        "mapped CoreAudio ring buffer '{}' ({} Hz, {} ch, {} frames)",
        win_path,
        hdr->sample_rate,
        hdr->channels,
        hdr->capacity_frames);
    return true;
}

void CoreAudioBridgeBackend::close_shm() {
    if (this->shm_header) {
        spice_shm_set_active(this->shm_header, false);
        UnmapViewOfFile(this->shm_header);
        this->shm_header = nullptr;
    }
    if (this->shm_mapping) {
        CloseHandle(this->shm_mapping);
        this->shm_mapping = nullptr;
    }
    if (this->shm_file != INVALID_HANDLE_VALUE) {
        CloseHandle(this->shm_file);
        this->shm_file = INVALID_HANDLE_VALUE;
    }
}

const WAVEFORMATEXTENSIBLE &CoreAudioBridgeBackend::format() const noexcept {
    return this->format_;
}

HRESULT CoreAudioBridgeBackend::on_initialize(
    AUDCLNT_SHAREMODE *,
    DWORD *,
    REFERENCE_TIME *hnsBufferDuration,
    REFERENCE_TIME *hnsPeriodicity,
    const WAVEFORMATEX *pFormat,
    LPCGUID)
{
    if (!pFormat || !is_supported_pcm_or_float(pFormat)) {
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }

    copy_wave_format(&this->format_, pFormat);

    constexpr REFERENCE_TIME DEFAULT_REFTIME = 100000; // 10 ms
    REFERENCE_TIME requested = (hnsBufferDuration && *hnsBufferDuration > 0)
        ? *hnsBufferDuration
        : DEFAULT_REFTIME;
    this->period_reftime = requested;

    this->buffer_frames = std::max<uint32_t>(
        64,
        static_cast<uint32_t>(
            static_cast<double>(this->format_.Format.nSamplesPerSec) * this->period_reftime / 10000000.0 + 0.5));

    if (this->ensure_shm_mapped()) {
        const uint32_t min_polling_window = std::max<uint32_t>(
            this->buffer_frames,
            static_cast<uint32_t>(this->format_.Format.nSamplesPerSec / 50)); // >= 20 ms
        const uint32_t max_period = std::max<uint32_t>(64, this->shm_header->capacity_frames / 2);
        this->buffer_frames = std::min(min_polling_window, max_period);
        if (this->format_.Format.nSamplesPerSec != this->shm_header->sample_rate) {
            log_warning(
                "audio::coreaudio",
                "game sample rate ({} Hz) differs from CoreAudio host ({} Hz)",
                this->format_.Format.nSamplesPerSec,
                this->shm_header->sample_rate);
        }
    } else {
        log_warning("audio::coreaudio", "CoreAudio host SHM not ready yet; running with fallback scratch pacing");
    }

    if (hnsBufferDuration) {
        *hnsBufferDuration = this->period_reftime;
    }
    if (hnsPeriodicity) {
        *hnsPeriodicity = this->period_reftime;
    }

    log_info(
        "audio::coreaudio",
        "initialized CoreAudio bridge ({} ch, {} Hz, {}-bit, {} frames/period)",
        this->format_.Format.nChannels,
        this->format_.Format.nSamplesPerSec,
        this->format_.Format.wBitsPerSample,
        this->buffer_frames);

    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_get_buffer_size(uint32_t *out_buffer_frames) {
    if (!out_buffer_frames) {
        return E_POINTER;
    }
    *out_buffer_frames = this->buffer_frames;
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_get_stream_latency(REFERENCE_TIME *latency) {
    if (!latency) {
        return E_POINTER;
    }
    *latency = this->period_reftime;
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_get_current_padding(std::optional<uint32_t> &padding_frames) {
    if (this->shm_header) {
        const uint32_t queued = spice_shm_available_read(this->shm_header);
        padding_frames = std::min(queued, this->buffer_frames);
    } else {
        padding_frames = 0;
    }
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_is_format_supported(
    AUDCLNT_SHAREMODE *,
    const WAVEFORMATEX *pFormat,
    WAVEFORMATEX **ppClosestMatch)
{
    if (ppClosestMatch) {
        *ppClosestMatch = nullptr;
    }
    if (!is_supported_pcm_or_float(pFormat)) {
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    if (this->ensure_shm_mapped() && pFormat->nSamplesPerSec != this->shm_header->sample_rate) {
        return AUDCLNT_E_UNSUPPORTED_FORMAT;
    }
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_get_mix_format(WAVEFORMATEX **pp_device_format) {
    if (!pp_device_format) {
        return E_POINTER;
    }
    if (!this->ensure_shm_mapped()) {
        return E_NOTIMPL;
    }

    auto *fmt = reinterpret_cast<WAVEFORMATEXTENSIBLE *>(CoTaskMemAlloc(sizeof(WAVEFORMATEXTENSIBLE)));
    if (!fmt) {
        return E_OUTOFMEMORY;
    }
    std::memset(fmt, 0, sizeof(*fmt));

    const uint16_t ch = static_cast<uint16_t>(this->shm_header->channels);
    const uint32_t rate = this->shm_header->sample_rate;

    fmt->Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    fmt->Format.nChannels = ch;
    fmt->Format.nSamplesPerSec = rate;
    fmt->Format.wBitsPerSample = 32;
    fmt->Format.nBlockAlign = ch * 4;
    fmt->Format.nAvgBytesPerSec = rate * fmt->Format.nBlockAlign;
    fmt->Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    fmt->Samples.wValidBitsPerSample = 32;
    fmt->dwChannelMask = (ch == 2) ? (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT) : 0;
    fmt->SubFormat = GUID_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;

    *pp_device_format = reinterpret_cast<WAVEFORMATEX *>(fmt);
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_get_device_period(
    REFERENCE_TIME *default_device_period,
    REFERENCE_TIME *minimum_device_period)
{
    if (default_device_period) {
        *default_device_period = this->period_reftime;
    }
    if (minimum_device_period) {
        *minimum_device_period = this->period_reftime;
    }
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_start() {
    this->ensure_shm_mapped();
    if (this->shm_header) {
        spice_shm_set_active(this->shm_header, true);
    }
    if (!this->running.exchange(true)) {
        this->pacing_thread = std::thread(&CoreAudioBridgeBackend::pace_loop, this);
    }
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_stop() {
    if (this->shm_header) {
        spice_shm_set_active(this->shm_header, false);
    }
    if (this->running.exchange(false)) {
        if (this->pacing_thread.joinable()) {
            this->pacing_thread.join();
        }
    }
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_set_event_handle(HANDLE *event_handle) {
    if (!event_handle) {
        return E_POINTER;
    }
    this->relay_handle = *event_handle;
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_get_buffer(uint32_t num_frames_requested, BYTE **ppData) {
    if (!ppData) {
        return E_POINTER;
    }
    const size_t bytes = static_cast<size_t>(this->format_.Format.nBlockAlign) * num_frames_requested;
    if (this->scratch.size() < bytes) {
        this->scratch.resize(bytes);
    }
    *ppData = this->scratch.data();
    return S_OK;
}

HRESULT CoreAudioBridgeBackend::on_release_buffer(uint32_t num_frames_written, DWORD dwFlags) {
    if (num_frames_written == 0) {
        return S_OK;
    }
    if (!this->shm_header && !this->ensure_shm_mapped()) {
        return S_OK;
    }

    const uint32_t dst_ch = this->shm_header->channels;
    const uint32_t src_ch = this->format_.Format.nChannels;
    const size_t out_samples = static_cast<size_t>(num_frames_written) * dst_ch;
    if (this->float_scratch.size() < out_samples) {
        this->float_scratch.resize(out_samples);
    }

    if ((dwFlags & AUDCLNT_BUFFERFLAGS_SILENT) != 0) {
        std::fill_n(this->float_scratch.data(), out_samples, 0.0f);
    } else {
        const bool is_float = is_ieee_float(&this->format_.Format);
        const int sample_bytes = this->format_.Format.wBitsPerSample / 8;
        const BYTE *src = this->scratch.data();

        for (uint32_t f = 0; f < num_frames_written; ++f) {
            const BYTE *frame_ptr = src + static_cast<size_t>(f) * this->format_.Format.nBlockAlign;
            float *dst_frame = this->float_scratch.data() + static_cast<size_t>(f) * dst_ch;

            if (src_ch == dst_ch) {
                for (uint32_t c = 0; c < dst_ch; ++c) {
                    dst_frame[c] = read_sample(frame_ptr + c * sample_bytes, sample_bytes, is_float);
                }
            } else if (src_ch == 1 && dst_ch >= 2) {
                const float mono = read_sample(frame_ptr, sample_bytes, is_float);
                for (uint32_t c = 0; c < dst_ch; ++c) {
                    dst_frame[c] = mono;
                }
            } else if (src_ch >= 6 && dst_ch == 2) {
                // Standard 5.1/7.1 -> stereo fold-down (L/R + 0.707*C + 0.707*SL/SR)
                const float fl = read_sample(frame_ptr + 0 * sample_bytes, sample_bytes, is_float);
                const float fr = read_sample(frame_ptr + 1 * sample_bytes, sample_bytes, is_float);
                const float fc = read_sample(frame_ptr + 2 * sample_bytes, sample_bytes, is_float);
                const float sl = read_sample(frame_ptr + 4 * sample_bytes, sample_bytes, is_float);
                const float sr = read_sample(frame_ptr + 5 * sample_bytes, sample_bytes, is_float);
                dst_frame[0] = std::clamp(fl + 0.70710678f * (fc + sl), -1.0f, 1.0f);
                dst_frame[1] = std::clamp(fr + 0.70710678f * (fc + sr), -1.0f, 1.0f);
            } else {
                for (uint32_t c = 0; c < dst_ch; ++c) {
                    dst_frame[c] = (c < src_ch)
                        ? read_sample(frame_ptr + c * sample_bytes, sample_bytes, is_float)
                        : 0.0f;
                }
            }
        }
    }

    spice_shm_write(this->shm_header, this->float_scratch.data(), num_frames_written);
    return S_OK;
}

void CoreAudioBridgeBackend::pace_loop() {
    timeutils::PreciseSleepTimer timer;
    const uint32_t target_queued = std::max<uint32_t>(this->buffer_frames * 2, 256);

    while (this->running.load(std::memory_order_acquire)) {
        if (this->shm_header) {
            const uint32_t queued = spice_shm_available_read(this->shm_header);
            if (queued <= target_queued) {
                if (this->relay_handle) {
                    SetEvent(this->relay_handle);
                }
            }
            timer.sleep(1);
        } else {
            if (this->relay_handle) {
                SetEvent(this->relay_handle);
            }
            const DWORD sleep_ms = std::max<DWORD>(1, static_cast<DWORD>(this->period_reftime / 10000));
            timer.sleep(sleep_ms);
        }
    }
}
