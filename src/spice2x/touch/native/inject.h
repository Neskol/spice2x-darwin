#pragma once

#include <windows.h>

struct tagTOUCHINPUT;

namespace nativetouch::inject {
    void attach_window(HWND window);
    void register_and_attach_window(HWND window);
    void set_preferred_injection_window(HWND window);
    HWND get_injection_window();
    bool hook_available(HMODULE module);
    bool hook(HMODULE module);
    bool is_software_injection();
    bool is_software_touch_handle(HANDLE touch_input);
    bool fill_software_touch_input(
        HANDLE touch_input, UINT count, tagTOUCHINPUT *inputs, int cb_size);
    bool inject_synthetic_touch(POINT position, bool down);
    bool inject_synthetic_touch_screen(POINT screen_position, bool down);
    bool inject_synthetic_touch_from_canvas(POINT position, SIZE canvas, bool down);
    void set_synthetic_cursor_override(HWND window, POINT screen_position, bool enabled);
    bool transform_touch_input(tagTOUCHINPUT *point);
}
