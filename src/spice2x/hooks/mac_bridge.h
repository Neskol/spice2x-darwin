#pragma once

#include <cstdint>
#include <windows.h>

struct SpiceMacBridgeShmHeader;

namespace hooks::mac_bridge {
    struct HidLightChannel {
        uint8_t report_id;
        uint8_t bit_size;
        uint16_t byte_offset;
        uint8_t bit_offset;
        int32_t logical_min;
        int32_t logical_max;
        char name[32];
    };

    struct HidLightDescriptor {
        uint32_t index;
        uint16_t vendor_id;
        uint16_t product_id;
        uint16_t usage_page;
        uint16_t usage;
        uint32_t report_id;
        uint32_t output_report_len;
        uint32_t value_count;
        int32_t logical_min;
        int32_t logical_max;
        char product_name[128];
        char device_id[128];
        HidLightChannel channels[64];
    };

    SpiceMacBridgeShmHeader *get_shm();
    bool is_connected();
    bool is_host_focused();
    bool is_host_vkey_down(uint8_t vk);
    bool get_main_cursor_pos(HWND hwnd, POINT *out_client_pt);
    bool is_main_left_down();
    bool is_main_right_down();
    void poll_pointer_events(HWND focus_window);
    uint32_t hid_light_count();
    bool get_hid_light_descriptor(uint32_t index, HidLightDescriptor *out);
    void write_hid_light_report(uint32_t index, const uint8_t *bytes, uint32_t len);
    void install_network_hooks();
}
