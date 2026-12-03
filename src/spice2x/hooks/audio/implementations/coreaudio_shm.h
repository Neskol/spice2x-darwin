#pragma once

#include <cstdint>
#include <cstring>

// Must match Sources/CSpiceAudioBridge/include/SpiceAudioRingBuffer.h exactly.
static constexpr uint32_t SPICE_AUDIO_SHM_MAGIC = 0x53504155u; // 'SPAU'
static constexpr uint32_t SPICE_AUDIO_SHM_VERSION = 1u;
static constexpr uint32_t SPICE_AUDIO_MAX_CHANNELS = 8u;

struct SpiceAudioShmHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t capacity_frames; // Power of two
    uint32_t flags;
    uint8_t  _pad0[40];

    // Producer-owned cache line
    uint64_t write_frame;
    uint32_t stream_active;
    uint32_t producer_epoch;
    uint8_t  _pad1[48];

    // Consumer-owned cache line
    uint64_t read_frame;
    uint64_t underrun_count;
    uint8_t  _pad2[48];
};

static_assert(sizeof(SpiceAudioShmHeader) == 192, "SpiceAudioShmHeader ABI size mismatch");

inline bool spice_shm_is_valid(const SpiceAudioShmHeader *hdr) noexcept {
    if (!hdr) {
        return false;
    }
    const uint32_t cap = hdr->capacity_frames;
    const bool pow2 = cap != 0 && (cap & (cap - 1u)) == 0;
    return hdr->magic == SPICE_AUDIO_SHM_MAGIC
        && hdr->version == SPICE_AUDIO_SHM_VERSION
        && hdr->sample_rate > 0
        && hdr->channels > 0
        && hdr->channels <= SPICE_AUDIO_MAX_CHANNELS
        && pow2;
}

inline uint32_t spice_shm_available_read(const SpiceAudioShmHeader *hdr) noexcept {
    if (!spice_shm_is_valid(hdr)) {
        return 0;
    }
    const uint64_t w = __atomic_load_n(&hdr->write_frame, __ATOMIC_RELAXED);
    const uint64_t r = __atomic_load_n(&hdr->read_frame, __ATOMIC_ACQUIRE);
    if (w <= r) {
        return 0;
    }
    const uint64_t diff = w - r;
    return diff > hdr->capacity_frames ? hdr->capacity_frames : static_cast<uint32_t>(diff);
}

inline uint32_t spice_shm_available_write(const SpiceAudioShmHeader *hdr) noexcept {
    if (!spice_shm_is_valid(hdr)) {
        return 0;
    }
    const uint64_t w = __atomic_load_n(&hdr->write_frame, __ATOMIC_RELAXED);
    const uint64_t r = __atomic_load_n(&hdr->read_frame, __ATOMIC_ACQUIRE);
    const uint64_t used = (w >= r) ? (w - r) : 0;
    if (used >= hdr->capacity_frames) {
        return 0;
    }
    return hdr->capacity_frames - static_cast<uint32_t>(used);
}

inline void spice_shm_set_active(SpiceAudioShmHeader *hdr, bool active) noexcept {
    if (hdr) {
        __atomic_store_n(&hdr->stream_active, active ? 1u : 0u, __ATOMIC_RELEASE);
    }
}

inline uint32_t spice_shm_write(
    SpiceAudioShmHeader *hdr,
    const float *interleaved_frames,
    uint32_t frame_count) noexcept
{
    if (!spice_shm_is_valid(hdr) || !interleaved_frames || frame_count == 0) {
        return 0;
    }

    const uint32_t avail = spice_shm_available_write(hdr);
    const uint32_t to_write = frame_count < avail ? frame_count : avail;
    if (to_write == 0) {
        return 0;
    }

    const uint32_t mask = hdr->capacity_frames - 1u;
    const uint32_t ch = hdr->channels;
    auto *buf = reinterpret_cast<float *>(reinterpret_cast<uint8_t *>(hdr) + sizeof(SpiceAudioShmHeader));
    const uint64_t w = __atomic_load_n(&hdr->write_frame, __ATOMIC_RELAXED);
    const uint32_t idx = static_cast<uint32_t>(w & mask);

    uint32_t first = hdr->capacity_frames - idx;
    if (first > to_write) {
        first = to_write;
    }
    std::memcpy(buf + static_cast<size_t>(idx) * ch, interleaved_frames, static_cast<size_t>(first) * ch * sizeof(float));

    const uint32_t second = to_write - first;
    if (second > 0) {
        std::memcpy(buf, interleaved_frames + static_cast<size_t>(first) * ch, static_cast<size_t>(second) * ch * sizeof(float));
    }

    __atomic_store_n(&hdr->write_frame, w + to_write, __ATOMIC_RELEASE);
    return to_write;
}
