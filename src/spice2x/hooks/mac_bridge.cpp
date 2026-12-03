#define _WIN32_WINNT 0x0601

#include <winsock2.h>
#include <ws2tcpip.h>

#include "mac_bridge.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "avs/game.h"
#include "hooks/graphics/graphics.h"
#include "touch/native/inject.h"
#include "util/detour.h"
#include "util/logging.h"

// Shared memory layout mirrored in Sources/CSpiceAudioBridge/include/SpiceMacBridgeShm.h
namespace {
    constexpr uint32_t MAC_BRIDGE_MAGIC = 0x53504231u;
    constexpr size_t MAC_POINTER_RING_SIZE = 64;
    constexpr size_t MAC_MAX_HID_LIGHTS = 8;
    constexpr size_t MAC_HID_MAX_REPORT_BYTES = 64;

    enum MacPointerKind : uint32_t {
        PTR_MOVE = 1,
        PTR_LEFT_DOWN = 2,
        PTR_LEFT_UP = 3,
        PTR_RIGHT_DOWN = 4,
        PTR_RIGHT_UP = 5,
    };

    enum MacPointerTarget : uint32_t {
        PTR_TARGET_MAIN = 0,
        PTR_TARGET_SUB = 1,
    };
}

#pragma pack(push, 1)
struct SpiceMacPointerEventRaw {
    uint32_t kind;
    uint32_t target;
    float normX;
    float normY;
};

struct SpiceMacHidLightChannelRaw {
    uint8_t reportID;
    uint8_t bitSize;
    uint16_t byteOffset;
    uint8_t bitOffset;
    uint8_t reserved[3];
    int32_t logicalMin;
    int32_t logicalMax;
    char name[32];
};

struct SpiceMacHidLightSlotRaw {
    uint32_t active;
    uint32_t vendorID;
    uint32_t productID;
    uint32_t usagePage;
    uint32_t usage;
    uint32_t reportID;
    uint32_t outputReportLen;
    uint32_t valueCount;
    int32_t logicalMin;
    int32_t logicalMax;
    uint64_t outputSeq;
    char productName[128];
    char deviceId[128];
    SpiceMacHidLightChannelRaw channels[MAC_HID_MAX_REPORT_BYTES];
    uint8_t outputReport[MAC_HID_MAX_REPORT_BYTES];
};

struct SpiceMacBridgeShmHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t ptrWriteIdx;
    uint32_t ptrReadIdx;
    SpiceMacPointerEventRaw ptrEvents[MAC_POINTER_RING_SIZE];
    uint32_t hostWindowFocused;
    uint32_t hostKeyMask[8];
    uint32_t hidLightCount;
    SpiceMacHidLightSlotRaw hidLights[MAC_MAX_HID_LIGHTS];
};
#pragma pack(pop)

namespace hooks::mac_bridge {

    static std::once_flag shm_init_once;
    static SpiceMacBridgeShmHeader *shm_ptr = nullptr;
    static bool main_left_down = false;
    static bool main_right_down = false;
    static bool main_cursor_valid = false;
    static float main_norm_x = 0.5f;
    static float main_norm_y = 0.5f;

    static void init_shm_once() {
        std::call_once(shm_init_once, [] {
            const char *path = getenv("SPICE_MAC_BRIDGE_SHM");
            if (!path || !*path) {
                return;
            }
            HANDLE file = CreateFileA(
                path,
                GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ | FILE_SHARE_WRITE,
                nullptr,
                OPEN_EXISTING,
                FILE_ATTRIBUTE_NORMAL,
                nullptr
            );
            if (file == INVALID_HANDLE_VALUE) {
                log_warning("mac_bridge", "failed to open SPICE_MAC_BRIDGE_SHM ({}): {}", path, GetLastError());
                return;
            }
            HANDLE mapping = CreateFileMappingA(
                file,
                nullptr,
                PAGE_READWRITE,
                0,
                sizeof(SpiceMacBridgeShmHeader),
                nullptr
            );
            CloseHandle(file);
            if (!mapping) {
                log_warning("mac_bridge", "CreateFileMapping failed: {}", GetLastError());
                return;
            }
            void *view = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SpiceMacBridgeShmHeader));
            CloseHandle(mapping);
            if (!view) {
                log_warning("mac_bridge", "MapViewOfFile failed: {}", GetLastError());
                return;
            }
            auto *hdr = reinterpret_cast<SpiceMacBridgeShmHeader *>(view);
            if (__atomic_load_n(&hdr->magic, __ATOMIC_ACQUIRE) != MAC_BRIDGE_MAGIC) {
                UnmapViewOfFile(view);
                return;
            }
            shm_ptr = hdr;
            log_info("mac_bridge", "connected SPICE_MAC_BRIDGE_SHM (hid_lights={})",
                __atomic_load_n(&hdr->hidLightCount, __ATOMIC_ACQUIRE));
        });
    }

    SpiceMacBridgeShmHeader *get_shm() {
        init_shm_once();
        return shm_ptr;
    }

    bool is_connected() {
        return get_shm() != nullptr;
    }

    bool is_host_focused() {
        auto *hdr = get_shm();
        if (!hdr) {
            return false;
        }
        return __atomic_load_n(&hdr->hostWindowFocused, __ATOMIC_ACQUIRE) != 0;
    }

    bool is_host_vkey_down(uint8_t vk) {
        auto *hdr = get_shm();
        if (!hdr) {
            return false;
        }
        const uint32_t word = __atomic_load_n(&hdr->hostKeyMask[vk >> 5], __ATOMIC_ACQUIRE);
        return (word & (1u << (vk & 31u))) != 0;
    }

    bool get_main_cursor_pos(HWND hwnd, POINT *out_client_pt) {
        if (!is_connected() || !main_cursor_valid || !out_client_pt || !hwnd || !IsWindow(hwnd)) {
            return false;
        }
        RECT rc {};
        if (!GetClientRect(hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) {
            return false;
        }
        const float cx_clamped = std::clamp(main_norm_x, 0.0f, 1.0f);
        const float cy_clamped = std::clamp(main_norm_y, 0.0f, 1.0f);
        out_client_pt->x = std::clamp(static_cast<LONG>(std::lround(cx_clamped * static_cast<float>(rc.right - 1))), 0L, rc.right - 1);
        out_client_pt->y = std::clamp(static_cast<LONG>(std::lround(cy_clamped * static_cast<float>(rc.bottom - 1))), 0L, rc.bottom - 1);
        return true;
    }

    bool is_main_left_down() {
        return main_left_down;
    }

    bool is_main_right_down() {
        return main_right_down;
    }

    static bool client_and_screen_point(HWND hwnd, float norm_x, float norm_y, POINT *client_pt, POINT *screen_pt) {
        if (!hwnd || !IsWindow(hwnd)) {
            return false;
        }
        RECT rc {};
        if (!GetClientRect(hwnd, &rc) || rc.right <= 0 || rc.bottom <= 0) {
            return false;
        }
        const float cx_clamped = std::clamp(norm_x, 0.0f, 1.0f);
        const float cy_clamped = std::clamp(norm_y, 0.0f, 1.0f);
        const LONG cx = std::clamp(static_cast<LONG>(std::lround(cx_clamped * static_cast<float>(rc.right - 1))), 0L, rc.right - 1);
        const LONG cy = std::clamp(static_cast<LONG>(std::lround(cy_clamped * static_cast<float>(rc.bottom - 1))), 0L, rc.bottom - 1);
        *client_pt = { cx, cy };
        *screen_pt = { cx, cy };
        return ClientToScreen(hwnd, screen_pt) != FALSE;
    }

    void poll_pointer_events(HWND focus_window) {
        auto *hdr = get_shm();
        if (!hdr) {
            return;
        }

        const uint32_t write_idx = __atomic_load_n(&hdr->ptrWriteIdx, __ATOMIC_ACQUIRE);
        uint32_t read_idx = __atomic_load_n(&hdr->ptrReadIdx, __ATOMIC_RELAXED);
        if (write_idx == read_idx) {
            return;
        }
        if (write_idx - read_idx > MAC_POINTER_RING_SIZE) {
            read_idx = write_idx - static_cast<uint32_t>(MAC_POINTER_RING_SIZE);
        }

        while (read_idx != write_idx) {
            const auto ev = hdr->ptrEvents[read_idx % MAC_POINTER_RING_SIZE];
            read_idx++;

            if (ev.target == PTR_TARGET_SUB) {
                HWND sub_target = nullptr;
                float touch_norm_x = ev.normX;
                float touch_norm_y = ev.normY;

                if (!GRAPHICS_WINDOWED && avs::game::is_model("KFC")) {
                    // Non-windowed SDVX handles subscreen WM_TOUCH on the primary injection window
                    // in portrait-rotated coordinates (matching api::modules::Touch::sdvx_touch_errata).
                    HWND inj = nativetouch::inject::get_injection_window();
                    sub_target = (inj != nullptr && IsWindow(inj))
                        ? inj
                        : ((SDVX_MAIN_WINDOW != nullptr && IsWindow(SDVX_MAIN_WINDOW)) ? SDVX_MAIN_WINDOW : focus_window);
                    touch_norm_x = 1.0f - std::clamp(ev.normY, 0.0f, 1.0f);
                    touch_norm_y = std::clamp(ev.normX, 0.0f, 1.0f);
                } else if (SDVX_SUBSCREEN_WINDOW != nullptr && IsWindow(SDVX_SUBSCREEN_WINDOW)) {
                    sub_target = SDVX_SUBSCREEN_WINDOW;
                }

                if (ev.kind == PTR_LEFT_UP) {
                    nativetouch::inject::inject_synthetic_touch_screen({ 0, 0 }, false);
                } else if (ev.kind == PTR_LEFT_DOWN && sub_target != nullptr) {
                    POINT client_pt {}, screen_pt {};
                    if (client_and_screen_point(sub_target, touch_norm_x, touch_norm_y, &client_pt, &screen_pt)) {
                        nativetouch::inject::inject_synthetic_touch_screen(screen_pt, true);
                    }
                }
                continue;
            }

            HWND target_hwnd = (SDVX_MAIN_WINDOW != nullptr && IsWindow(SDVX_MAIN_WINDOW))
                ? SDVX_MAIN_WINDOW
                : focus_window;

            POINT client_pt {}, screen_pt {};
            if (!client_and_screen_point(target_hwnd, ev.normX, ev.normY, &client_pt, &screen_pt)) {
                continue;
            }

            // Main screen: track virtual cursor + synthetic touch override without warping OS cursor.
            main_norm_x = std::clamp(ev.normX, 0.0f, 1.0f);
            main_norm_y = std::clamp(ev.normY, 0.0f, 1.0f);
            main_cursor_valid = true;
            const LPARAM lparam = MAKELPARAM(client_pt.x, client_pt.y);
            switch (ev.kind) {
                case PTR_MOVE:
                    nativetouch::inject::set_synthetic_cursor_override(target_hwnd, screen_pt, main_left_down);
                    PostMessageW(target_hwnd, WM_MOUSEMOVE, main_left_down ? MK_LBUTTON : 0, lparam);
                    break;
                case PTR_LEFT_DOWN:
                    main_left_down = true;
                    nativetouch::inject::set_synthetic_cursor_override(target_hwnd, screen_pt, true);
                    PostMessageW(target_hwnd, WM_LBUTTONDOWN, MK_LBUTTON, lparam);
                    break;
                case PTR_LEFT_UP:
                    main_left_down = false;
                    nativetouch::inject::set_synthetic_cursor_override(target_hwnd, screen_pt, true);
                    PostMessageW(target_hwnd, WM_LBUTTONUP, 0, lparam);
                    break;
                case PTR_RIGHT_DOWN:
                    main_right_down = true;
                    PostMessageW(target_hwnd, WM_RBUTTONDOWN, MK_RBUTTON, lparam);
                    break;
                case PTR_RIGHT_UP:
                    main_right_down = false;
                    PostMessageW(target_hwnd, WM_RBUTTONUP, 0, lparam);
                    break;
                default:
                    break;
            }
        }
        __atomic_store_n(&hdr->ptrReadIdx, read_idx, __ATOMIC_RELEASE);
    }

    uint32_t hid_light_count() {
        auto *hdr = get_shm();
        if (!hdr) {
            return 0;
        }
        return std::min<uint32_t>(
            __atomic_load_n(&hdr->hidLightCount, __ATOMIC_ACQUIRE),
            static_cast<uint32_t>(MAC_MAX_HID_LIGHTS)
        );
    }

    bool get_hid_light_descriptor(uint32_t index, HidLightDescriptor *out) {
        auto *hdr = get_shm();
        if (!hdr || !out || index >= hid_light_count()) {
            return false;
        }
        const auto &slot = hdr->hidLights[index];
        if (__atomic_load_n(&slot.active, __ATOMIC_ACQUIRE) == 0) {
            return false;
        }
        out->index = index;
        out->vendor_id = static_cast<uint16_t>(slot.vendorID);
        out->product_id = static_cast<uint16_t>(slot.productID);
        out->usage_page = static_cast<uint16_t>(slot.usagePage);
        out->usage = static_cast<uint16_t>(slot.usage);
        out->report_id = slot.reportID;
        out->output_report_len = slot.outputReportLen;
        out->value_count = std::min<uint32_t>(slot.valueCount, static_cast<uint32_t>(MAC_HID_MAX_REPORT_BYTES));
        out->logical_min = slot.logicalMin;
        out->logical_max = slot.logicalMax;
        memcpy(out->product_name, slot.productName, sizeof(out->product_name));
        out->product_name[sizeof(out->product_name) - 1] = '\0';
        memcpy(out->device_id, slot.deviceId, sizeof(out->device_id));
        out->device_id[sizeof(out->device_id) - 1] = '\0';
        for (uint32_t c = 0; c < out->value_count; c++) {
            out->channels[c].report_id = slot.channels[c].reportID;
            out->channels[c].bit_size = slot.channels[c].bitSize;
            out->channels[c].byte_offset = slot.channels[c].byteOffset;
            out->channels[c].bit_offset = slot.channels[c].bitOffset;
            out->channels[c].logical_min = slot.channels[c].logicalMin;
            out->channels[c].logical_max = slot.channels[c].logicalMax;
            memcpy(out->channels[c].name, slot.channels[c].name, sizeof(out->channels[c].name));
            out->channels[c].name[sizeof(out->channels[c].name) - 1] = '\0';
        }
        return true;
    }

    void write_hid_light_report(uint32_t index, const uint8_t *bytes, uint32_t len) {
        auto *hdr = get_shm();
        if (!hdr || !bytes || index >= MAC_MAX_HID_LIGHTS) {
            return;
        }
        auto &slot = hdr->hidLights[index];
        if (__atomic_load_n(&slot.active, __ATOMIC_ACQUIRE) == 0) {
            return;
        }
        const uint32_t copy_len = std::min<uint32_t>(
            len,
            std::min<uint32_t>(slot.outputReportLen, static_cast<uint32_t>(MAC_HID_MAX_REPORT_BYTES))
        );
        if (copy_len == 0) {
            return;
        }
        if (memcmp(slot.outputReport, bytes, copy_len) == 0) {
            return;
        }
        memcpy(slot.outputReport, bytes, copy_len);
        __atomic_add_fetch(&slot.outputSeq, 1ULL, __ATOMIC_RELEASE);
    }

    namespace {
        constexpr uint32_t NET_AI_MAGIC = 0x53504149u; // "SPAI"
        constexpr uint32_t SYNTH_DNS_BASE = 0x7FFA0000u; // 127.250.0.0/16

        struct NetAiHdr {
            uint32_t magic;
            ADDRINFOA ai;
        };

        std::once_flag net_hooks_once;
        sockaddr_in net_proxy_addr {};
        uint16_t net_proxy_port = 0;

        std::mutex net_state_mutex;
        std::unordered_set<SOCKET> nb_sockets;
        std::unordered_map<uint32_t, std::string> synth_ip_to_host;
        std::unordered_map<std::string, uint32_t> synth_host_to_ip;
        uint32_t next_synth_suffix = 1;

        decltype(connect) *connect_orig = nullptr;
        decltype(WSAConnect) *WSAConnect_orig = nullptr;
        decltype(ioctlsocket) *ioctlsocket_orig = nullptr;
        decltype(WSAEventSelect) *WSAEventSelect_orig = nullptr;
        decltype(closesocket) *closesocket_orig = nullptr;
        decltype(getaddrinfo) *getaddrinfo_orig = nullptr;
        decltype(freeaddrinfo) *freeaddrinfo_orig = nullptr;

        NetAiHdr *net_hdr_from_ai(ADDRINFOA *ai) {
            if (!ai) {
                return nullptr;
            }
            auto *hdr = reinterpret_cast<NetAiHdr *>(
                reinterpret_cast<BYTE *>(ai) - offsetof(NetAiHdr, ai));
            return (hdr->magic == NET_AI_MAGIC) ? hdr : nullptr;
        }

        bool is_local_or_numeric_ipv4(const char *node) {
            if (!node || !node[0]) {
                return true;
            }
            if (_stricmp(node, "localhost") == 0 ||
                _stricmp(node, "ip6-localhost") == 0 ||
                strcmp(node, "::1") == 0) {
                return true;
            }
            unsigned int a = 0, b = 0, c = 0, d = 0;
            char tail = 0;
            if (sscanf(node, "%u.%u.%u.%u%c", &a, &b, &c, &d, &tail) == 4 &&
                a <= 255 && b <= 255 && c <= 255 && d <= 255) {
                return true;
            }
            return false;
        }

        uint32_t alloc_synth_ipv4_host(const char *hostname) {
            std::string key(hostname);
            for (char &ch : key) {
                ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
            }
            std::lock_guard<std::mutex> lock(net_state_mutex);
            auto it = synth_host_to_ip.find(key);
            if (it != synth_host_to_ip.end()) {
                return it->second;
            }
            const uint32_t suffix = (next_synth_suffix++ % 65000u) + 1u;
            const uint32_t ip = SYNTH_DNS_BASE | suffix;
            synth_host_to_ip.emplace(key, ip);
            synth_ip_to_host[ip] = hostname;
            return ip;
        }

        bool send_all_compat(SOCKET s, const uint8_t *data, int len) {
            int sent = 0;
            while (sent < len) {
                int n = send(s, reinterpret_cast<const char *>(data + sent), len - sent, 0);
                if (n > 0) {
                    sent += n;
                    continue;
                }
                if (n == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
                    fd_set wfds;
                    FD_ZERO(&wfds);
                    FD_SET(s, &wfds);
                    timeval tv { 0, 50000 };
                    if (select(0, nullptr, &wfds, nullptr, &tv) > 0) {
                        continue;
                    }
                }
                return false;
            }
            return true;
        }

        bool recv_ack_byte(SOCKET s, uint8_t *out_byte) {
            for (int tries = 0; tries < 200; tries++) {
                int n = recv(s, reinterpret_cast<char *>(out_byte), 1, 0);
                if (n == 1) {
                    return true;
                }
                if (n == 0) {
                    return false;
                }
                if (WSAGetLastError() == WSAEWOULDBLOCK) {
                    fd_set rfds;
                    FD_ZERO(&rfds);
                    FD_SET(s, &rfds);
                    timeval tv { 0, 50000 };
                    if (select(0, &rfds, nullptr, nullptr, &tv) > 0) {
                        continue;
                    }
                }
                return false;
            }
            return false;
        }

        int WSAAPI ioctlsocket_hook(SOCKET s, long cmd, u_long *argp) {
            if (static_cast<u_long>(cmd) == FIONBIO && argp != nullptr) {
                std::lock_guard<std::mutex> lock(net_state_mutex);
                if (*argp != 0) {
                    nb_sockets.insert(s);
                } else {
                    nb_sockets.erase(s);
                }
            }
            return ioctlsocket_orig(s, cmd, argp);
        }

        int WSAAPI WSAEventSelect_hook(SOCKET s, WSAEVENT hEventObject, long lNetworkEvents) {
            if (lNetworkEvents != 0) {
                std::lock_guard<std::mutex> lock(net_state_mutex);
                nb_sockets.insert(s);
            }
            return WSAEventSelect_orig(s, hEventObject, lNetworkEvents);
        }

        int WSAAPI closesocket_hook(SOCKET s) {
            {
                std::lock_guard<std::mutex> lock(net_state_mutex);
                nb_sockets.erase(s);
            }
            return closesocket_orig(s);
        }

        void WSAAPI freeaddrinfo_hook(PADDRINFOA ai) {
            while (ai) {
                ADDRINFOA *next = ai->ai_next;
                NetAiHdr *hdr = net_hdr_from_ai(ai);
                if (hdr) {
                    free(ai->ai_canonname);
                    free(ai->ai_addr);
                    free(hdr);
                } else {
                    freeaddrinfo_orig(ai);
                    break;
                }
                ai = next;
            }
        }

        INT WSAAPI getaddrinfo_hook(
                PCSTR pNodeName,
                PCSTR pServiceName,
                const ADDRINFOA *pHints,
                PADDRINFOA *ppResult) {
            if (!ppResult) {
                return EAI_FAIL;
            }
            if (is_local_or_numeric_ipv4(pNodeName)) {
                return getaddrinfo_orig(pNodeName, pServiceName, pHints, ppResult);
            }
            if (pHints && pHints->ai_family == AF_INET6) {
                return EAI_FAMILY;
            }

            const uint32_t synth_ip = alloc_synth_ipv4_host(pNodeName);
            int port = 0;
            if (pServiceName && pServiceName[0]) {
                port = atoi(pServiceName);
                if (port < 0 || port > 65535) {
                    port = 0;
                }
            }

            const size_t name_len = strlen(pNodeName) + 1;
            auto *hdr = static_cast<NetAiHdr *>(calloc(1, sizeof(NetAiHdr)));
            auto *sa = static_cast<sockaddr_in *>(calloc(1, sizeof(sockaddr_in)));
            auto *canon = static_cast<char *>(malloc(name_len));
            if (!hdr || !sa || !canon) {
                free(hdr);
                free(sa);
                free(canon);
                return EAI_MEMORY;
            }
            hdr->magic = NET_AI_MAGIC;
            memcpy(canon, pNodeName, name_len);

            sa->sin_family = AF_INET;
            sa->sin_addr.s_addr = htonl(synth_ip);
            sa->sin_port = htons(static_cast<u_short>(port));

            ADDRINFOA *ai = &hdr->ai;
            ai->ai_family = AF_INET;
            ai->ai_socktype = (pHints && pHints->ai_socktype) ? pHints->ai_socktype : SOCK_STREAM;
            ai->ai_protocol = (pHints && pHints->ai_protocol) ? pHints->ai_protocol : IPPROTO_TCP;
            ai->ai_addrlen = sizeof(*sa);
            ai->ai_addr = reinterpret_cast<sockaddr *>(sa);
            ai->ai_canonname = canon;
            ai->ai_next = nullptr;
            *ppResult = ai;
            return 0;
        }

        int proxy_connect_impl(SOCKET s, const sockaddr *name, int namelen, bool via_wsa,
                LPWSABUF lpCallerData, LPWSABUF lpCalleeData, LPQOS lpSQOS, LPQOS lpGQOS) {
            auto call_orig = [&](const sockaddr *sa, int len) -> int {
                if (via_wsa) {
                    return WSAConnect_orig(s, sa, len, lpCallerData, lpCalleeData, lpSQOS, lpGQOS);
                }
                return connect_orig(s, sa, len);
            };

            if (net_proxy_port == 0 || !name || namelen < static_cast<int>(sizeof(sockaddr_in)) ||
                    name->sa_family != AF_INET) {
                return call_orig(name, namelen);
            }

            int sock_type = 0;
            int opt_len = sizeof(sock_type);
            if (getsockopt(s, SOL_SOCKET, SO_TYPE, reinterpret_cast<char *>(&sock_type), &opt_len) != 0 ||
                    sock_type != SOCK_STREAM) {
                return call_orig(name, namelen);
            }

            const auto *sin = reinterpret_cast<const sockaddr_in *>(name);
            const uint32_t dst_ip_host = ntohl(sin->sin_addr.s_addr);
            const uint16_t dst_port = ntohs(sin->sin_port);
            if (dst_port == 0 || (dst_ip_host == INADDR_LOOPBACK && dst_port == net_proxy_port)) {
                return call_orig(name, namelen);
            }

            bool is_nb = false;
            std::string synth_host;
            {
                std::lock_guard<std::mutex> lock(net_state_mutex);
                is_nb = (nb_sockets.find(s) != nb_sockets.end());
                auto it = synth_ip_to_host.find(dst_ip_host);
                if (it != synth_ip_to_host.end()) {
                    synth_host = it->second;
                }
            }

            uint8_t pkt[270] {};
            int pkt_len = 0;
            pkt[0] = 'S'; pkt[1] = 'P'; pkt[2] = 'N'; pkt[3] = '1';
            pkt[4] = is_nb ? 0x00 : 0x01; // wantAck only when blocking
            pkt[6] = static_cast<uint8_t>((dst_port >> 8) & 0xFF);
            pkt[7] = static_cast<uint8_t>(dst_port & 0xFF);
            if (!synth_host.empty() && synth_host.size() <= 255) {
                pkt[5] = 3;
                pkt[8] = static_cast<uint8_t>(synth_host.size());
                memcpy(&pkt[9], synth_host.data(), synth_host.size());
                pkt_len = 9 + static_cast<int>(synth_host.size());
            } else {
                pkt[5] = 1;
                memcpy(&pkt[8], &sin->sin_addr.s_addr, 4);
                pkt_len = 12;
            }

            const int rc = call_orig(reinterpret_cast<const sockaddr *>(&net_proxy_addr), sizeof(net_proxy_addr));
            const int orig_err = (rc == SOCKET_ERROR) ? WSAGetLastError() : 0;
            if (rc == SOCKET_ERROR && orig_err != WSAEWOULDBLOCK) {
                WSASetLastError(orig_err);
                return SOCKET_ERROR;
            }

            if (rc == SOCKET_ERROR && orig_err == WSAEWOULDBLOCK) {
                fd_set wfds, efds;
                FD_ZERO(&wfds);
                FD_ZERO(&efds);
                FD_SET(s, &wfds);
                FD_SET(s, &efds);
                timeval tv { 0, 100000 };
                if (select(0, nullptr, &wfds, &efds, &tv) <= 0 || FD_ISSET(s, &efds)) {
                    WSASetLastError(WSAECONNREFUSED);
                    return SOCKET_ERROR;
                }
                int so_err = 0;
                int so_len = sizeof(so_err);
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&so_err), &so_len) == 0 && so_err != 0) {
                    WSASetLastError(so_err);
                    return SOCKET_ERROR;
                }
            }

            if (!send_all_compat(s, pkt, pkt_len)) {
                WSASetLastError(WSAECONNREFUSED);
                return SOCKET_ERROR;
            }

            if (!is_nb) {
                uint8_t ack = 1;
                if (!recv_ack_byte(s, &ack) || ack != 0) {
                    WSASetLastError(WSAECONNREFUSED);
                    return SOCKET_ERROR;
                }
                return 0;
            }

            WSASetLastError(orig_err);
            return rc;
        }

        int WSAAPI connect_hook(SOCKET s, const sockaddr *name, int namelen) {
            return proxy_connect_impl(s, name, namelen, false, nullptr, nullptr, nullptr, nullptr);
        }

        int WSAAPI WSAConnect_hook(SOCKET s, const sockaddr *name, int namelen,
                LPWSABUF lpCallerData, LPWSABUF lpCalleeData, LPQOS lpSQOS, LPQOS lpGQOS) {
            return proxy_connect_impl(s, name, namelen, true, lpCallerData, lpCalleeData, lpSQOS, lpGQOS);
        }
    }

    void install_network_hooks() {
        std::call_once(net_hooks_once, [] {
            const char *proxy_env = getenv("SPICE_MAC_NET_PROXY");
            if (!proxy_env || !*proxy_env) {
                return;
            }

            char host_buf[64] {};
            unsigned int port_val = 0;
            if (sscanf(proxy_env, "%63[^:]:%u", host_buf, &port_val) != 2 ||
                    port_val == 0 || port_val > 65535) {
                log_warning("mac_bridge", "invalid SPICE_MAC_NET_PROXY='{}'", proxy_env);
                return;
            }

            net_proxy_port = static_cast<uint16_t>(port_val);
            net_proxy_addr = {};
            net_proxy_addr.sin_family = AF_INET;
            net_proxy_addr.sin_addr.s_addr = inet_addr(host_buf);
            net_proxy_addr.sin_port = htons(net_proxy_port);

            HMODULE ws = GetModuleHandleA("ws2_32.dll");
            if (!ws) {
                ws = LoadLibraryA("ws2_32.dll");
            }
            if (!ws) {
                log_warning("mac_bridge", "ws2_32.dll unavailable for native network bridge");
                return;
            }

            bool ok = true;
            ok &= detour::trampoline_try("ws2_32.dll", "connect",
                    reinterpret_cast<void *>(connect_hook), reinterpret_cast<void **>(&connect_orig));
            ok &= detour::trampoline_try("ws2_32.dll", "WSAConnect",
                    reinterpret_cast<void *>(WSAConnect_hook), reinterpret_cast<void **>(&WSAConnect_orig));
            ok &= detour::trampoline_try("ws2_32.dll", "ioctlsocket",
                    reinterpret_cast<void *>(ioctlsocket_hook), reinterpret_cast<void **>(&ioctlsocket_orig));
            ok &= detour::trampoline_try("ws2_32.dll", "WSAEventSelect",
                    reinterpret_cast<void *>(WSAEventSelect_hook), reinterpret_cast<void **>(&WSAEventSelect_orig));
            ok &= detour::trampoline_try("ws2_32.dll", "closesocket",
                    reinterpret_cast<void *>(closesocket_hook), reinterpret_cast<void **>(&closesocket_orig));
            ok &= detour::trampoline_try("ws2_32.dll", "getaddrinfo",
                    reinterpret_cast<void *>(getaddrinfo_hook), reinterpret_cast<void **>(&getaddrinfo_orig));
            ok &= detour::trampoline_try("ws2_32.dll", "freeaddrinfo",
                    reinterpret_cast<void *>(freeaddrinfo_hook), reinterpret_cast<void **>(&freeaddrinfo_orig));

            void *faa = reinterpret_cast<void *>(GetProcAddress(ws, "FreeAddrInfoA"));
            void *fai = reinterpret_cast<void *>(GetProcAddress(ws, "freeaddrinfo"));
            if (faa && faa != fai) {
                decltype(freeaddrinfo) *freeaddrinfoA_orig = nullptr;
                detour::trampoline_try("ws2_32.dll", "FreeAddrInfoA",
                        reinterpret_cast<void *>(freeaddrinfo_hook), reinterpret_cast<void **>(&freeaddrinfoA_orig));
            }

            if (ok) {
                log_info("mac_bridge", "installed native OS network hooks -> {}", proxy_env);
            } else {
                log_warning("mac_bridge", "one or more ws2_32 hooks failed for native OS network bridge");
            }
        });
    }
}
