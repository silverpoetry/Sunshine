/**
 * @file src/platform/windows/misc.cpp
 * @brief Miscellaneous definitions for Windows.
 */
// standard includes
#include <array>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <iterator>
#include <set>
#include <sstream>
#include <vector>

// lib includes
#include <boost/algorithm/string.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/program_options/parsers.hpp>

// local includes required before platform includes
#include "src/boost_process_compat.h"

// prevent clang format from "optimizing" the header include order
// clang-format off
#include <dwmapi.h>
#include <iphlpapi.h>
#include <iterator>
#include <timeapi.h>
#include <UserEnv.h>
#include <WinSock2.h>
#include <Windows.h>
#include <WinUser.h>
#include <wincodec.h>
#include <wlanapi.h>
#include <WS2tcpip.h>
#include <WtsApi32.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
// clang-format on

// Boost overrides NTDDI_VERSION, so we re-override it here
#undef NTDDI_VERSION
/**
 * @def NTDDI_VERSION
 * @brief Macro for NTDDI VERSION.
 */
#define NTDDI_VERSION NTDDI_WIN10
#include <Shlwapi.h>

// local includes
#include "clipboard_virtual_files.h"
#include "cursor_image.h"
#include "misc.h"
#include "nvprefs/nvprefs_interface.h"
#include "src/entry_handler.h"
#include "src/globals.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/utility.h"
#include "utf_utils.h"

// UDP_SEND_MSG_SIZE was added in the Windows 10 20H1 SDK
#ifndef UDP_SEND_MSG_SIZE
  /**
   * @def UDP_SEND_MSG_SIZE
   * @brief Macro for UDP SEND MSG SIZE.
   */
  #define UDP_SEND_MSG_SIZE 2
#endif

// PROC_THREAD_ATTRIBUTE_JOB_LIST is currently missing from MinGW headers
#ifndef PROC_THREAD_ATTRIBUTE_JOB_LIST
  /**
   * @def PROC_THREAD_ATTRIBUTE_JOB_LIST
   * @brief Macro for PROC THREAD ATTRIBUTE JOB LIST.
   */
  #define PROC_THREAD_ATTRIBUTE_JOB_LIST ProcThreadAttributeValue(13, FALSE, TRUE, FALSE)
#endif

#include <qos2.h>

#ifndef WLAN_API_MAKE_VERSION
  /**
   * @def WLAN_API_MAKE_VERSION(_major, _minor)
   * @brief Macro for WLAN API MAKE VERSION.
   */
  #define WLAN_API_MAKE_VERSION(_major, _minor) (((DWORD) (_minor)) << 16 | (_major))
#endif

#include <winternl.h>
extern "C" {
  /**
   * @brief Dynamically resolve NtSetTimerResolution from ntdll.
   *
   * @param DesiredResolution Desired resolution.
   * @param SetResolution Set resolution.
   * @param CurrentResolution Current resolution.
   * @return NTSTATUS reported by the system timer-resolution request.
   */
  NTSTATUS NTAPI NtSetTimerResolution(ULONG DesiredResolution, BOOLEAN SetResolution, PULONG CurrentResolution);
}

namespace {

  std::atomic<bool> used_nt_set_timer_resolution = false;

  bool nt_set_timer_resolution_max() {
    ULONG maximum;
    ULONG minimum;
    if (ULONG current; !NT_SUCCESS(NtQueryTimerResolution(&minimum, &maximum, &current)) || !NT_SUCCESS(NtSetTimerResolution(maximum, TRUE, &current))) {
      return false;
    }
    return true;
  }

  bool nt_set_timer_resolution_min() {
    ULONG maximum;
    ULONG minimum;
    if (ULONG current; !NT_SUCCESS(NtQueryTimerResolution(&minimum, &maximum, &current)) || !NT_SUCCESS(NtSetTimerResolution(minimum, TRUE, &current))) {
      return false;
    }
    return true;
  }

}  // namespace

namespace bp = boost::process::v1;

using namespace std::literals;

namespace platf {
  /**
   * @brief Owning pointer for `GetAdaptersAddresses` results.
   */
  using adapteraddrs_t = util::c_ptr<IP_ADAPTER_ADDRESSES>;

  namespace {
    // Windows declares LCS_sRGB as the implementation-defined multi-character
    // literal 'sRGB'. Build the documented signature explicitly so GCC and
    // Clang agree with MSVC without requiring a warning suppression.
    constexpr DWORD lcs_srgb_signature =
      (static_cast<DWORD>('s') << 24) |
      (static_cast<DWORD>('R') << 16) |
      (static_cast<DWORD>('G') << 8) |
      static_cast<DWORD>('B');

    void fnv1a32_append(std::uint32_t &hash, std::string_view bytes) {
      for (unsigned char byte : bytes) {
        hash ^= byte;
        hash *= 16777619u;
      }
    }

    bool hash_bitmap(std::uint32_t &hash, HBITMAP bitmap) {
      if (!bitmap) {
        return true;
      }

      BITMAP bm {};
      if (GetObjectW(bitmap, sizeof(bm), &bm) != sizeof(bm)) {
        return false;
      }

      const auto height = static_cast<std::size_t>(bm.bmHeight < 0 ? -bm.bmHeight : bm.bmHeight);
      const auto byte_count = static_cast<std::size_t>(bm.bmWidthBytes) * height;
      std::vector<std::uint8_t> pixels(byte_count);
      if (byte_count != 0 && GetBitmapBits(bitmap, static_cast<LONG>(byte_count), pixels.data()) != static_cast<LONG>(byte_count)) {
        return false;
      }

      const std::array metadata {
        static_cast<std::int64_t>(bm.bmWidth),
        static_cast<std::int64_t>(bm.bmHeight),
        static_cast<std::int64_t>(bm.bmWidthBytes),
        static_cast<std::int64_t>(bm.bmPlanes),
        static_cast<std::int64_t>(bm.bmBitsPixel),
      };
      fnv1a32_append(hash, {reinterpret_cast<const char *>(metadata.data()), sizeof(metadata)});
      if (!pixels.empty()) {
        fnv1a32_append(hash, {reinterpret_cast<const char *>(pixels.data()), pixels.size()});
      }
      return true;
    }

    int bitmap_width(HBITMAP bitmap) {
      BITMAP bm {};
      if (!bitmap || GetObjectW(bitmap, sizeof(bm), &bm) != sizeof(bm)) {
        return 0;
      }
      return bm.bmWidth;
    }

    int bitmap_height(HBITMAP bitmap) {
      BITMAP bm {};
      if (!bitmap || GetObjectW(bitmap, sizeof(bm), &bm) != sizeof(bm)) {
        return 0;
      }
      return bm.bmHeight;
    }
  }  // namespace

  bool enabled_mouse_keys = false;  ///< Tracks whether Windows Mouse Keys was enabled before Sunshine changed it.
  MOUSEKEYS previous_mouse_keys_state;  ///< Previous mouse keys state.

  HANDLE qos_handle = nullptr;  ///< QoS handle.

  decltype(QOSCreateHandle) *fn_QOSCreateHandle = nullptr;  ///< Fn QoS create handle.
  decltype(QOSAddSocketToFlow) *fn_QOSAddSocketToFlow = nullptr;  ///< Fn QoS add socket to flow.
  decltype(QOSRemoveSocketFromFlow) *fn_QOSRemoveSocketFromFlow = nullptr;  ///< Fn QoS remove socket from flow.

  HANDLE wlan_handle = nullptr;  ///< Wlan handle.

  decltype(WlanOpenHandle) *fn_WlanOpenHandle = nullptr;  ///< Fn wlan open handle.
  decltype(WlanCloseHandle) *fn_WlanCloseHandle = nullptr;  ///< Fn wlan close handle.
  decltype(WlanFreeMemory) *fn_WlanFreeMemory = nullptr;  ///< Fn wlan free memory.
  decltype(WlanEnumInterfaces) *fn_WlanEnumInterfaces = nullptr;  ///< Fn wlan enum interfaces.
  decltype(WlanSetInterface) *fn_WlanSetInterface = nullptr;  ///< Fn wlan set interface.

  bool native_cursor_supported() {
    return true;
  }

  std::optional<cursor_info_t> probe_native_cursor() {
    CURSORINFO cursor_info {
      .cbSize = sizeof(CURSORINFO),
    };
    if (!GetCursorInfo(&cursor_info)) {
      BOOST_LOG(debug) << "GetCursorInfo() failed: "sv << GetLastError();
      return std::nullopt;
    }

    cursor_info_t result {};
    result.visible = (cursor_info.flags & CURSOR_SHOWING) != 0 && cursor_info.hCursor;
    result.x = cursor_info.ptScreenPos.x;
    result.y = cursor_info.ptScreenPos.y;

    if (!result.visible) {
      return result;
    }

    result.handle_id = reinterpret_cast<std::uintptr_t>(cursor_info.hCursor);

    ICONINFO icon_info {};
    if (!GetIconInfo(cursor_info.hCursor, &icon_info)) {
      BOOST_LOG(debug) << "GetIconInfo() failed: "sv << GetLastError();
      return std::nullopt;
    }

    auto icon_cleanup = util::fail_guard([&]() {
      if (icon_info.hbmColor) {
        DeleteObject(icon_info.hbmColor);
      }
      if (icon_info.hbmMask) {
        DeleteObject(icon_info.hbmMask);
      }
    });

    int width = bitmap_width(icon_info.hbmColor);
    int height = bitmap_height(icon_info.hbmColor);
    if (width <= 0 || height <= 0) {
      width = bitmap_width(icon_info.hbmMask);
      height = bitmap_height(icon_info.hbmMask) / 2;
    }

    constexpr int max_cursor_dimension = 96;
    if (width <= 0 || height <= 0 || width > max_cursor_dimension || height > max_cursor_dimension) {
      BOOST_LOG(debug) << "Ignoring unsupported cursor dimensions "sv << width << 'x' << height;
      return std::nullopt;
    }

    result.width = static_cast<std::uint16_t>(width);
    result.height = static_cast<std::uint16_t>(height);
    result.hotspot_x = static_cast<std::uint16_t>(icon_info.xHotspot);
    result.hotspot_y = static_cast<std::uint16_t>(icon_info.yHotspot);
    result.format = icon_info.hbmColor ? cursor_format_e::bgra : cursor_format_e::monochrome;

    std::uint32_t shape_hash = 2166136261u;
    if (hash_bitmap(shape_hash, icon_info.hbmColor) && hash_bitmap(shape_hash, icon_info.hbmMask)) {
      const std::array metadata {
        static_cast<std::uint32_t>(result.format),
        static_cast<std::uint32_t>(result.width),
        static_cast<std::uint32_t>(result.height),
        static_cast<std::uint32_t>(result.hotspot_x),
        static_cast<std::uint32_t>(result.hotspot_y),
      };
      fnv1a32_append(shape_hash, {reinterpret_cast<const char *>(metadata.data()), sizeof(metadata)});
      result.shape_id = shape_hash ? shape_hash : 1;
    } else {
      const auto fallback_id = static_cast<std::uint32_t>(result.handle_id);
      result.shape_id = fallback_id ? fallback_id : 1;
    }

    return result;
  }

  std::optional<cursor_info_t> capture_native_cursor_shape(const cursor_info_t &cursor) {
    if (!cursor.visible || !cursor.handle_id) {
      return cursor;
    }

    auto cursor_handle = reinterpret_cast<HCURSOR>(cursor.handle_id);
    const auto width = static_cast<int>(cursor.width);
    const auto height = static_cast<int>(cursor.height);

    cursor_info_t result = cursor;
    const auto image_size = static_cast<std::size_t>(width) * height * 4;

    BITMAPINFO bmi {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screen_dc = GetDC(nullptr);
    HDC mem_dc = CreateCompatibleDC(screen_dc);
    ReleaseDC(nullptr, screen_dc);
    if (!mem_dc) {
      BOOST_LOG(debug) << "CreateCompatibleDC() failed: "sv << GetLastError();
      return std::nullopt;
    }

    auto dc_cleanup = util::fail_guard([&]() {
      DeleteDC(mem_dc);
    });

    const auto render_on_background = [&](std::uint32_t background, std::vector<std::uint8_t> &destination) {
      void *pixels = nullptr;
      auto dib = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &pixels, nullptr, 0);
      if (!dib || !pixels) {
        BOOST_LOG(debug) << "CreateDIBSection() failed: "sv << GetLastError();
        if (dib) {
          DeleteObject(dib);
        }
        return false;
      }

      auto dib_cleanup = util::fail_guard([&]() {
        DeleteObject(dib);
      });

      auto old_bitmap = SelectObject(mem_dc, dib);
      if (!old_bitmap || old_bitmap == HGDI_ERROR) {
        BOOST_LOG(debug) << "SelectObject() failed: "sv << GetLastError();
        return false;
      }

      std::fill_n(static_cast<std::uint32_t *>(pixels), image_size / 4, background);
      if (!DrawIconEx(mem_dc, 0, 0, cursor_handle, width, height, 0, nullptr, DI_NORMAL)) {
        BOOST_LOG(debug) << "DrawIconEx() failed: "sv << GetLastError();
        SelectObject(mem_dc, old_bitmap);
        return false;
      }

      GdiFlush();
      destination.resize(image_size);
      std::memcpy(destination.data(), pixels, destination.size());
      SelectObject(mem_dc, old_bitmap);
      return true;
    };

    std::vector<std::uint8_t> black_render;
    std::vector<std::uint8_t> white_render;
    if (!render_on_background(0xFF000000u, black_render) || !render_on_background(0xFFFFFFFFu, white_render)) {
      return std::nullopt;
    }

    if (cursor.format == cursor_format_e::monochrome) {
      result.image_data = windows::cursor_image::reconstruct_monochrome(
        black_render,
        white_render,
        cursor.width,
        cursor.height
      );
    } else {
      result.image_data = windows::cursor_image::reconstruct_bgra(black_render, white_render);
    }
    if (result.image_data.empty()) {
      return std::nullopt;
    }

    return result;
  }

  std::filesystem::path appdata() {
    WCHAR sunshine_path[MAX_PATH];
    GetModuleFileNameW(nullptr, sunshine_path, _countof(sunshine_path));
    return std::filesystem::path {sunshine_path}.remove_filename() / L"config"sv;
  }

  std::string from_sockaddr(const sockaddr *const socket_address) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = socket_address->sa_family;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) socket_address)->sin6_addr, data, INET6_ADDRSTRLEN);
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) socket_address)->sin_addr, data, INET_ADDRSTRLEN);
    }

    return std::string {data};
  }

  std::pair<std::uint16_t, std::string> from_sockaddr_ex(const sockaddr *const ip_addr) {
    char data[INET6_ADDRSTRLEN] = {};

    auto family = ip_addr->sa_family;
    std::uint16_t port = 0;
    if (family == AF_INET6) {
      inet_ntop(AF_INET6, &((sockaddr_in6 *) ip_addr)->sin6_addr, data, INET6_ADDRSTRLEN);
      port = ((sockaddr_in6 *) ip_addr)->sin6_port;
    } else if (family == AF_INET) {
      inet_ntop(AF_INET, &((sockaddr_in *) ip_addr)->sin_addr, data, INET_ADDRSTRLEN);
      port = ((sockaddr_in *) ip_addr)->sin_port;
    }

    return {port, std::string {data}};
  }

  /**
   * @brief Read Windows adapter addresses with automatic buffer sizing.
   *
   * @return Adapter-address list populated by GetAdaptersAddresses.
   */
  adapteraddrs_t get_adapteraddrs() {
    adapteraddrs_t info {nullptr};
    ULONG size = 0;

    while (GetAdaptersAddresses(AF_UNSPEC, 0, nullptr, info.get(), &size) == ERROR_BUFFER_OVERFLOW) {
      info.reset((PIP_ADAPTER_ADDRESSES) malloc(size));
    }

    return info;
  }

  std::string get_mac_address(const std::string_view &address) {
    adapteraddrs_t info = get_adapteraddrs();
    for (auto adapter_pos = info.get(); adapter_pos != nullptr; adapter_pos = adapter_pos->Next) {
      for (auto addr_pos = adapter_pos->FirstUnicastAddress; addr_pos != nullptr; addr_pos = addr_pos->Next) {
        if (adapter_pos->PhysicalAddressLength != 0 && address == from_sockaddr(addr_pos->Address.lpSockaddr)) {
          std::stringstream mac_addr;
          mac_addr << std::hex;
          for (int i = 0; i < adapter_pos->PhysicalAddressLength; i++) {
            if (i > 0) {
              mac_addr << ':';
            }
            mac_addr << std::setw(2) << std::setfill('0') << (int) adapter_pos->PhysicalAddress[i];
          }
          return mac_addr.str();
        }
      }
    }
    BOOST_LOG(warning) << "Unable to find MAC address for "sv << address;
    return "00:00:00:00:00:00"s;
  }

  namespace {
    /**
     * @brief Own only handles opened for an actual input desktop transition.
     * @details CloseDesktop fails while the handle is bound to the calling thread.
     * Keep the borrowed initial desktop so the worker can restore it before exiting.
     */
    struct desktop_binding_t {
      HDESK initial = nullptr;  ///< Borrowed from GetThreadDesktop, never closed here.
      HDESK owned = nullptr;  ///< Handle opened by this worker for an actual switch.

      ~desktop_binding_t() {
        if (owned) {
          if (initial) {
            SetThreadDesktop(initial);
          }
          CloseDesktop(owned);
        }
      }
    };
  }  // namespace

  /**
   * @brief Synchronize the calling thread with the current input desktop.
   * @return Borrowed desktop handle for this thread or null on failure.
   */
  HDESK syncThreadDesktop() {
    auto hDesk = OpenInputDesktop(DF_ALLOWOTHERACCOUNTHOOK, FALSE, GENERIC_ALL);
    if (!hDesk) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to Open Input Desktop [0x"sv << util::hex(err).to_string_view() << ']';

      return nullptr;
    }

    const auto current = GetThreadDesktop(GetCurrentThreadId());
    // OpenInputDesktop returns a different handle even for the same object.
    // Avoid rebinding the desktop on every output probe and capture retry.
    static const auto same_object = reinterpret_cast<decltype(&CompareObjectHandles)>(
      GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "CompareObjectHandles")
    );
    if (current && same_object && same_object(current, hDesk)) {
      CloseDesktop(hDesk);
      return current;
    }

    thread_local desktop_binding_t binding;
    if (!binding.owned) {
      binding.initial = current;
    }
    const bool restoring = binding.initial && same_object && same_object(binding.initial, hDesk);
    const auto target = restoring ? binding.initial : hDesk;
    if (!SetThreadDesktop(target)) {
      const auto err = GetLastError();
      CloseDesktop(hDesk);
      BOOST_LOG(error) << "Failed to sync desktop to thread [0x"sv << util::hex(err).to_string_view() << ']';
      return nullptr;
    }
    if (binding.owned) {
      CloseDesktop(binding.owned);
    }
    if (restoring) {
      CloseDesktop(hDesk);
    }
    binding.owned = restoring ? nullptr : hDesk;
    return target;
  }

  /**
   * @brief Write status details to the log.
   */
  void print_status(const std::string_view &prefix, HRESULT status) {
    char err_string[1024];

    DWORD bytes = FormatMessage(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, status, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), err_string, sizeof(err_string), nullptr);

    BOOST_LOG(error) << prefix << ": "sv << std::string_view {err_string, bytes};
  }

  /**
   * @brief Check whether a Windows access token belongs to an administrator.
   *
   * @param user_token Windows access token to inspect.
   * @return True when the inspected token has administrator privileges.
   */
  bool IsUserAdmin(HANDLE user_token) {
    WINBOOL ret;
    SID_IDENTIFIER_AUTHORITY NtAuthority = SECURITY_NT_AUTHORITY;
    PSID AdministratorsGroup;
    ret = AllocateAndInitializeSid(
      &NtAuthority,
      2,
      SECURITY_BUILTIN_DOMAIN_RID,
      DOMAIN_ALIAS_RID_ADMINS,
      0,
      0,
      0,
      0,
      0,
      0,
      &AdministratorsGroup
    );
    if (ret) {
      if (!CheckTokenMembership(user_token, AdministratorsGroup, &ret)) {
        ret = false;
        BOOST_LOG(error) << "Failed to verify token membership for administrative access: " << GetLastError();
      }
      FreeSid(AdministratorsGroup);
    } else {
      BOOST_LOG(error) << "Unable to allocate SID to check administrative access: " << GetLastError();
    }

    return ret;
  }

  /**
   * @brief Obtain the current sessions user's primary token with elevated privileges.
   * @return The user's token. If user has admin capability it will be elevated, otherwise it will be a limited token. On error, `nullptr`.
   *
   * @param elevated Whether the command should run with elevated privileges.
   */
  HANDLE retrieve_users_token(bool elevated) {
    DWORD consoleSessionId;
    HANDLE userToken;
    TOKEN_ELEVATION_TYPE elevationType;
    DWORD dwSize;

    // Get the session ID of the active console session
    consoleSessionId = WTSGetActiveConsoleSessionId();
    if (0xFFFFFFFF == consoleSessionId) {
      // If there is no active console session, log a warning and return null
      BOOST_LOG(warning) << "There isn't an active user session, therefore it is not possible to execute commands under the users profile.";
      return nullptr;
    }

    // Get the user token for the active console session
    if (!WTSQueryUserToken(consoleSessionId, &userToken)) {
      BOOST_LOG(debug) << "QueryUserToken failed, this would prevent commands from launching under the users profile.";
      return nullptr;
    }

    // We need to know if this is an elevated token or not.
    // Get the elevation type of the user token
    // Elevation - Default: User is not an admin, UAC enabled/disabled does not matter.
    // Elevation - Limited: User is an admin, has UAC enabled.
    // Elevation - Full:    User is an admin, has UAC disabled.
    if (!GetTokenInformation(userToken, TokenElevationType, &elevationType, sizeof(TOKEN_ELEVATION_TYPE), &dwSize)) {
      BOOST_LOG(debug) << "Retrieving token information failed: " << GetLastError();
      CloseHandle(userToken);
      return nullptr;
    }

    // User is currently not an administrator
    // The documentation for this scenario is conflicting, so we'll double check to see if user is actually an admin.
    if (elevated && (elevationType == TokenElevationTypeDefault && !IsUserAdmin(userToken))) {
      // We don't have to strip the token or do anything here, but let's give the user a warning so they're aware what is happening.
      BOOST_LOG(warning) << "This command requires elevation and the current user account logged in does not have administrator rights. "
                         << "For security reasons Sunshine will retain the same access level as the current user and will not elevate it.";
    }

    // User has a limited token, this means they have UAC enabled and is an Administrator
    if (elevated && elevationType == TokenElevationTypeLimited) {
      TOKEN_LINKED_TOKEN linkedToken;
      // Retrieve the administrator token that is linked to the limited token
      if (!GetTokenInformation(userToken, TokenLinkedToken, reinterpret_cast<void *>(&linkedToken), sizeof(TOKEN_LINKED_TOKEN), &dwSize)) {
        // If the retrieval failed, log an error message and return null
        BOOST_LOG(error) << "Retrieving linked token information failed: " << GetLastError();
        CloseHandle(userToken);

        // There is no scenario where this should be hit, except for an actual error.
        return nullptr;
      }

      // Since we need the elevated token, we'll replace it with their administrative token.
      CloseHandle(userToken);
      userToken = linkedToken.LinkedToken;
    }

    // We don't need to do anything for TokenElevationTypeFull users here, because they're already elevated.
    return userToken;
  }

  /**
   * @brief Merge user environment variables into a Windows environment block.
   *
   * @param env Environment variables for the child process.
   * @param shell_token Shell token.
   * @return True when the user environment block was merged into `env`.
   */
  bool merge_user_environment_block(bp::environment &env, HANDLE shell_token) {
    // Get the target user's environment block
    PVOID env_block;
    if (!CreateEnvironmentBlock(&env_block, shell_token, FALSE)) {
      return false;
    }

    // Parse the environment block and populate env
    for (auto c = (PWCHAR) env_block; *c != UNICODE_NULL; c += wcslen(c) + 1) {
      // Environment variable entries end with a null-terminator, so std::wstring() will get an entire entry.
      std::string env_tuple = utf_utils::to_utf8(std::wstring {c});
      std::string env_name = env_tuple.substr(0, env_tuple.find('='));
      std::string env_val = env_tuple.substr(env_tuple.find('=') + 1);

      // Perform a case-insensitive search to see if this variable name already exists
      if (auto itr = std::find_if(env.begin(), env.end(), [&](const auto &e) {
            return boost::iequals(e.get_name(), env_name);
          });
          itr != env.end()) {
        // Use this existing name if it is already present to ensure we merge properly
        env_name = itr->get_name();
      }

      // For the PATH variable, we will merge the values together
      if (boost::iequals(env_name, "PATH")) {
        env[env_name] = env_val + ";" + env[env_name].to_string();
      } else {
        // Other variables will be superseded by those in the user's environment block
        env[env_name] = env_val;
      }
    }

    DestroyEnvironmentBlock(env_block);
    return true;
  }

  /**
   * @brief Check if the current process is running with system-level privileges.
   * @return `true` if the current process has system-level privileges, `false` otherwise.
   */
  bool is_running_as_system() {
    BOOL ret;
    PSID SystemSid;
    DWORD dwSize = SECURITY_MAX_SID_SIZE;

    // Allocate memory for the SID structure
    SystemSid = LocalAlloc(LMEM_FIXED, dwSize);
    if (SystemSid == nullptr) {
      BOOST_LOG(error) << "Failed to allocate memory for the SID structure: " << GetLastError();
      return false;
    }

    // Create a SID for the local system account
    ret = CreateWellKnownSid(WinLocalSystemSid, nullptr, SystemSid, &dwSize);
    if (ret) {
      // Check if the current process token contains this SID
      if (!CheckTokenMembership(nullptr, SystemSid, &ret)) {
        BOOST_LOG(error) << "Failed to check token membership: " << GetLastError();
        ret = false;
      }
    } else {
      BOOST_LOG(error) << "Failed to create a SID for the local system account. This may happen if the system is out of memory or if the SID buffer is too small: " << GetLastError();
    }

    // Free the memory allocated for the SID structure
    LocalFree(SystemSid);
    return ret;
  }

  // Note: This does NOT append a null terminator
  /**
   * @brief Append a null-terminated string to a Windows environment block.
   *
   * @param env_block Env block.
   * @param offset Byte offset used when converting from the wide string buffer.
   * @param wstr Wide-character string being converted to UTF-8.
   */
  void append_string_to_environment_block(wchar_t *env_block, int &offset, const std::wstring &wstr) {
    std::memcpy(&env_block[offset], wstr.data(), wstr.length() * sizeof(wchar_t));
    offset += wstr.length();
  }

  /**
   * @brief Create environment block.
   *
   * @param env Environment variables for the child process.
   * @return Created environment block object or status.
   */
  std::wstring create_environment_block(const bp::environment &env) {
    int size = 0;
    for (const auto &entry : env) {
      auto name = entry.get_name();
      auto value = entry.to_string();
      size += utf_utils::from_utf8(name).length() + 1 /* L'=' */ + utf_utils::from_utf8(value).length() + 1 /* L'\0' */;
    }

    size += 1 /* L'\0' */;

    std::vector<wchar_t> env_block(size);
    int offset = 0;
    for (const auto &entry : env) {
      auto name = entry.get_name();
      auto value = entry.to_string();

      // Construct the NAME=VAL\0 string
      append_string_to_environment_block(env_block.data(), offset, utf_utils::from_utf8(name));
      env_block[offset] = L'=';
      offset++;
      append_string_to_environment_block(env_block.data(), offset, utf_utils::from_utf8(value));
      env_block[offset] = L'\0';
      offset++;
    }

    // Append a final null terminator
    env_block[offset] = L'\0';
    offset++;

    return std::wstring(env_block.data(), offset);
  }

  /**
   * @brief Allocate and initialize a Windows process-thread attribute list.
   *
   * @param attribute_count Attribute count.
   * @return Initialized attribute list, or nullptr when allocation fails.
   */
  LPPROC_THREAD_ATTRIBUTE_LIST allocate_proc_thread_attr_list(DWORD attribute_count) {
    SIZE_T size;
    InitializeProcThreadAttributeList(nullptr, attribute_count, 0, &size);

    auto list = (LPPROC_THREAD_ATTRIBUTE_LIST) HeapAlloc(GetProcessHeap(), 0, size);
    if (list == nullptr) {
      return nullptr;
    }

    if (!InitializeProcThreadAttributeList(list, attribute_count, 0, &size)) {
      HeapFree(GetProcessHeap(), 0, list);
      return nullptr;
    }

    return list;
  }

  /**
   * @brief Release proc thread attr list resources.
   *
   * @param list Multi-string list returned by the Windows API.
   */
  void free_proc_thread_attr_list(LPPROC_THREAD_ATTRIBUTE_LIST list) {
    DeleteProcThreadAttributeList(list);
    HeapFree(GetProcessHeap(), 0, list);
  }

  /**
   * @brief Create a `bp::child` object from the results of launching a process.
   * @param process_launched A boolean indicating if the launch was successful.
   * @param cmd The command that was used to launch the process.
   * @param ec A reference to an `std::error_code` object that will store any error that occurred during the launch.
   * @param process_info A reference to a `PROCESS_INFORMATION` structure that contains information about the new process.
   * @return A `bp::child` object representing the new process, or an empty `bp::child` object if the launch failed.
   */
  bp::child create_boost_child_from_results(bool process_launched, const std::string &cmd, std::error_code &ec, PROCESS_INFORMATION &process_info) {
    // Use RAII to ensure the process is closed when we're done with it, even if there was an error.
    auto close_process_handles = util::fail_guard([process_launched, process_info]() {
      if (process_launched) {
        CloseHandle(process_info.hThread);
        CloseHandle(process_info.hProcess);
      }
    });

    if (ec) {
      // If there was an error, return an empty bp::child object
      return bp::child();
    }

    if (process_launched) {
      // If the launch was successful, create a new bp::child object representing the new process
      auto child = bp::child((bp::pid_t) process_info.dwProcessId);
      BOOST_LOG(info) << cmd << " running with PID "sv << child.id();
      return child;
    } else {
      auto winerror = GetLastError();
      BOOST_LOG(error) << "Failed to launch process: "sv << winerror;
      ec = std::make_error_code(std::errc::invalid_argument);
      // We must NOT attach the failed process here, since this case can potentially be induced by ACL
      // manipulation (denying yourself execute permission) to cause an escalation of privilege.
      // So to protect ourselves against that, we'll return an empty child process instead.
      return bp::child();
    }
  }

  /**
   * @brief Impersonate the current user and invoke the callback function.
   * @param user_token A handle to the user's token that was obtained from the shell.
   * @param callback A function that will be executed while impersonating the user.
   * @return Object that will store any error that occurred during the impersonation
   */
  std::error_code impersonate_current_user(HANDLE user_token, std::function<void()> callback) {
    std::error_code ec;
    // Impersonate the user when launching the process. This will ensure that appropriate access
    // checks are done against the user token, not our SYSTEM token. It will also allow network
    // shares and mapped network drives to be used as launch targets, since those credentials
    // are stored per-user.
    if (!ImpersonateLoggedOnUser(user_token)) {
      auto winerror = GetLastError();
      // Log the failure of impersonating the user and its error code
      BOOST_LOG(error) << "Failed to impersonate user: "sv << winerror;
      ec = std::make_error_code(std::errc::permission_denied);
      return ec;
    }

    // Execute the callback function while impersonating the user
    callback();

    // End impersonation of the logged on user. If this fails (which is extremely unlikely),
    // we will be running with an unknown user token. The only safe thing to do in that case
    // is terminate ourselves.
    if (!RevertToSelf()) {
      auto winerror = GetLastError();
      // Log the failure of reverting to self and its error code
      BOOST_LOG(fatal) << "Failed to revert to self after impersonation: "sv << winerror;
      DebugBreak();
    }

    return ec;
  }

  /**
   * @brief Create a `STARTUPINFOEXW` structure for launching a process.
   * @param file A pointer to a `FILE` object that will be used as the standard output and error for the new process, or null if not needed.
   * @param job A job object handle to insert the new process into. This pointer must remain valid for the life of this startup info!
   * @param ec A reference to a `std::error_code` object that will store any error that occurred during the creation of the structure.
   * @return A structure that contains information about how to launch the new process.
   */
  STARTUPINFOEXW create_startup_info(FILE *file, HANDLE *job, std::error_code &ec) {
    // Initialize a zeroed-out STARTUPINFOEXW structure and set its size
    STARTUPINFOEXW startup_info = {};
    startup_info.StartupInfo.cb = sizeof(startup_info);

    // Allocate a process attribute list with space for 2 elements
    startup_info.lpAttributeList = allocate_proc_thread_attr_list(2);
    if (startup_info.lpAttributeList == nullptr) {
      // If the allocation failed, set ec to an appropriate error code and return the structure
      ec = std::make_error_code(std::errc::not_enough_memory);
      return startup_info;
    }

    if (file) {
      // If a file was provided, get its handle and use it as the standard output and error for the new process
      HANDLE log_file_handle = (HANDLE) _get_osfhandle(_fileno(file));

      // Populate std handles if the caller gave us a log file to use
      startup_info.StartupInfo.dwFlags |= STARTF_USESTDHANDLES;
      startup_info.StartupInfo.hStdInput = nullptr;
      startup_info.StartupInfo.hStdOutput = log_file_handle;
      startup_info.StartupInfo.hStdError = log_file_handle;

      // Allow the log file handle to be inherited by the child process (without inheriting all of
      // our inheritable handles, such as our own log file handle created by SunshineSvc).
      //
      // Note: The value we point to here must be valid for the lifetime of the attribute list,
      // so we need to point into the STARTUPINFO instead of our log_file_variable on the stack.
      UpdateProcThreadAttribute(startup_info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &startup_info.StartupInfo.hStdOutput, sizeof(startup_info.StartupInfo.hStdOutput), nullptr, nullptr);
    }

    if (job) {
      // Atomically insert the new process into the specified job.
      //
      // Note: The value we point to here must be valid for the lifetime of the attribute list,
      // so we take a HANDLE* instead of just a HANDLE to use the caller's stack storage.
      UpdateProcThreadAttribute(startup_info.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, job, sizeof(*job), nullptr, nullptr);
    }

    return startup_info;
  }

  /**
   * @brief This function overrides HKEY_CURRENT_USER and HKEY_CLASSES_ROOT using the provided token.
   * @param token The primary token identifying the user to use, or `nullptr` to restore original keys.
   * @return `true` if the override or restore operation was successful.
   */
  bool override_per_user_predefined_keys(HANDLE token) {
    HKEY user_classes_root = nullptr;
    if (token) {
      auto err = RegOpenUserClassesRoot(token, 0, GENERIC_ALL, &user_classes_root);
      if (err != ERROR_SUCCESS) {
        BOOST_LOG(error) << "Failed to open classes root for target user: "sv << err;
        return false;
      }
    }
    auto close_classes_root = util::fail_guard([user_classes_root]() {
      if (user_classes_root) {
        RegCloseKey(user_classes_root);
      }
    });

    HKEY user_key = nullptr;
    if (token) {
      impersonate_current_user(token, [&]() {
        // RegOpenCurrentUser() doesn't take a token. It assumes we're impersonating the desired user.
        auto err = RegOpenCurrentUser(GENERIC_ALL, &user_key);
        if (err != ERROR_SUCCESS) {
          BOOST_LOG(error) << "Failed to open user key for target user: "sv << err;
          user_key = nullptr;
        }
      });
      if (!user_key) {
        return false;
      }
    }
    auto close_user = util::fail_guard([user_key]() {
      if (user_key) {
        RegCloseKey(user_key);
      }
    });

    auto err = RegOverridePredefKey(HKEY_CLASSES_ROOT, user_classes_root);
    if (err != ERROR_SUCCESS) {
      BOOST_LOG(error) << "Failed to override HKEY_CLASSES_ROOT: "sv << err;
      return false;
    }

    err = RegOverridePredefKey(HKEY_CURRENT_USER, user_key);
    if (err != ERROR_SUCCESS) {
      BOOST_LOG(error) << "Failed to override HKEY_CURRENT_USER: "sv << err;
      RegOverridePredefKey(HKEY_CLASSES_ROOT, nullptr);
      return false;
    }

    return true;
  }

  /**
   * @brief Quote/escape an argument according to the Windows parsing convention.
   * @param argument The raw argument to process.
   * @return An argument string suitable for use by CreateProcess().
   */
  std::wstring escape_argument(const std::wstring &argument) {
    // If there are no characters requiring quoting/escaping, we're done
    if (argument.find_first_of(L" \t\n\v\"") == argument.npos) {
      return argument;
    }

    // The algorithm implemented here comes from a MSDN blog post:
    // https://web.archive.org/web/20120201194949/http://blogs.msdn.com/b/twistylittlepassagesallalike/archive/2011/04/23/everyone-quotes-arguments-the-wrong-way.aspx
    std::wstring escaped_arg;
    escaped_arg.push_back(L'"');
    for (auto it = argument.begin();; it++) {
      auto backslash_count = 0U;
      while (it != argument.end() && *it == L'\\') {
        it++;
        backslash_count++;
      }

      if (it == argument.end()) {
        escaped_arg.append(backslash_count * 2, L'\\');
        break;
      } else if (*it == L'"') {
        escaped_arg.append(backslash_count * 2 + 1, L'\\');
      } else {
        escaped_arg.append(backslash_count, L'\\');
      }

      escaped_arg.push_back(*it);
    }
    escaped_arg.push_back(L'"');
    return escaped_arg;
  }

  /**
   * @brief Escape an argument according to cmd's parsing convention.
   * @param argument An argument already escaped by `escape_argument()`.
   * @return An argument string suitable for use by cmd.exe.
   */
  std::wstring escape_argument_for_cmd(const std::wstring &argument) {
    // Start with the original string and modify from there
    std::wstring escaped_arg = argument;

    // Look for the next cmd metacharacter
    size_t match_pos = 0;
    while ((match_pos = escaped_arg.find_first_of(L"()%!^\"<>&|", match_pos)) != std::wstring::npos) {
      // Insert an escape character and skip past the match
      escaped_arg.insert(match_pos, 1, L'^');
      match_pos += 2;
    }

    return escaped_arg;
  }

  /**
   * @brief Resolve the given raw command into a proper command string for CreateProcess().
   * @details This converts URLs and non-executable file paths into a runnable command like ShellExecute().
   * @param raw_cmd The raw command provided by the user.
   * @param working_dir The working directory for the new process.
   * @param token The user token currently being impersonated or `nullptr` if running as ourselves.
   * @param creation_flags The creation flags for CreateProcess(), which may be modified by this function.
   * @return A command string suitable for use by CreateProcess().
   */
  std::wstring resolve_command_string(const std::string &raw_cmd, const std::wstring &working_dir, HANDLE token, DWORD &creation_flags) {
    std::wstring raw_cmd_w = utf_utils::from_utf8(raw_cmd);

    // First, convert the given command into parts so we can get the executable/file/URL without parameters
    auto raw_cmd_parts = boost::program_options::split_winmain(raw_cmd_w);
    if (raw_cmd_parts.empty()) {
      // This is highly unexpected, but we'll just return the raw string and hope for the best.
      BOOST_LOG(warning) << "Failed to split command string: "sv << raw_cmd;
      return utf_utils::from_utf8(raw_cmd);
    }

    auto raw_target = raw_cmd_parts.at(0);
    std::wstring lookup_string;
    HRESULT res;

    if (PathIsURLW(raw_target.c_str())) {
      std::array<WCHAR, 128> scheme;

      DWORD out_len = scheme.size();
      res = UrlGetPartW(raw_target.c_str(), scheme.data(), &out_len, URL_PART_SCHEME, 0);
      if (res != S_OK) {
        BOOST_LOG(warning) << "Failed to extract URL scheme from URL: "sv << raw_target << " ["sv << util::hex(res).to_string_view() << ']';
        return utf_utils::from_utf8(raw_cmd);
      }

      // If the target is a URL, the class is found using the URL scheme (prior to and not including the ':')
      lookup_string = scheme.data();
    } else {
      // If the target is not a URL, assume it's a regular file path
      auto extension = PathFindExtensionW(raw_target.c_str());
      if (extension == nullptr || *extension == 0) {
        // If the file has no extension, assume it's a command and allow CreateProcess()
        // to try to find it via PATH
        return utf_utils::from_utf8(raw_cmd);
      } else if (boost::iequals(extension, L".exe")) {
        // If the file has an .exe extension, we will bypass the resolution here and
        // directly pass the unmodified command string to CreateProcess(). The argument
        // escaping rules are subtly different between CreateProcess() and ShellExecute(),
        // and we want to preserve backwards compatibility with older configs.
        return utf_utils::from_utf8(raw_cmd);
      }

      // For regular files, the class is found using the file extension (including the dot)
      lookup_string = extension;
    }

    std::array<WCHAR, MAX_PATH> shell_command_string;
    bool needs_cmd_escaping = false;
    {
      // Overriding these predefined keys affects process-wide state, so serialize all calls
      // to ensure the handle state is consistent while we perform the command query.
      static std::mutex per_user_key_mutex;
      auto lg = std::lock_guard(per_user_key_mutex);

      // Override HKEY_CLASSES_ROOT and HKEY_CURRENT_USER to ensure we query the correct class info
      if (!override_per_user_predefined_keys(token)) {
        return utf_utils::from_utf8(raw_cmd);
      }

      // Find the command string for the specified class
      DWORD out_len = shell_command_string.size();
      res = AssocQueryStringW(ASSOCF_NOTRUNCATE, ASSOCSTR_COMMAND, lookup_string.c_str(), L"open", shell_command_string.data(), &out_len);

      // In some cases (UWP apps), we might not have a command for this target. If that happens,
      // we'll have to launch via cmd.exe. This prevents proper job tracking, but that was already
      // broken for UWP apps anyway due to how they are started by Windows. Even 'start /wait'
      // doesn't work properly for UWP, so really no termination tracking seems to work at all.
      //
      // FIXME: Maybe we can improve this in the future.
      if (res == HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION)) {
        BOOST_LOG(warning) << "Using trampoline to handle target: "sv << raw_cmd;
        std::wcscpy(shell_command_string.data(), L"cmd.exe /c start \"\" /wait \"%1\" %*");
        needs_cmd_escaping = true;

        // We must suppress the console window that would otherwise appear when starting cmd.exe.
        creation_flags &= ~CREATE_NEW_CONSOLE;
        creation_flags |= CREATE_NO_WINDOW;

        res = S_OK;
      }

      // Reset per-user keys back to the original value
      override_per_user_predefined_keys(nullptr);
    }

    if (res != S_OK) {
      BOOST_LOG(warning) << "Failed to query command string for raw command: "sv << raw_cmd << " ["sv << util::hex(res).to_string_view() << ']';
      return utf_utils::from_utf8(raw_cmd);
    }

    // Finally, construct the real command string that will be passed into CreateProcess().
    // We support common substitutions (%*, %1, %2, %L, %W, %V, etc), but there are other
    // uncommon ones that are unsupported here.
    //
    // https://web.archive.org/web/20111002101214/http://msdn.microsoft.com/en-us/library/windows/desktop/cc144101(v=vs.85).aspx
    std::wstring cmd_string {shell_command_string.data()};
    size_t match_pos = 0;
    while ((match_pos = cmd_string.find_first_of(L'%', match_pos)) != std::wstring::npos) {
      std::wstring match_replacement;

      // If no additional character exists after the match, the dangling '%' is stripped
      if (match_pos + 1 == cmd_string.size()) {
        cmd_string.erase(match_pos, 1);
        break;
      }

      // Shell command replacements are strictly '%' followed by a single non-'%' character
      auto next_char = std::tolower(cmd_string.at(match_pos + 1));
      switch (next_char) {
        // Escape character
        case L'%':
          match_replacement = L'%';
          break;

        // Argument replacements
        case L'0':
        case L'1':
        case L'2':
        case L'3':
        case L'4':
        case L'5':
        case L'6':
        case L'7':
        case L'8':
        case L'9':
          {
            // Arguments numbers are 1-based, except for %0 which is equivalent to %1
            int index = next_char - L'0';
            if (next_char != L'0') {
              index--;
            }

            // Replace with the matching argument, or nothing if the index is invalid
            if (index < raw_cmd_parts.size()) {
              match_replacement = raw_cmd_parts.at(index);
            }
            break;
          }

        // All arguments following the target
        case L'*':
          for (int i = 1; i < raw_cmd_parts.size(); i++) {
            // Insert a space before arguments after the first one
            if (i > 1) {
              match_replacement += L' ';
            }

            // Argument escaping applies only to %*, not the single substitutions like %2
            auto escaped_argument = escape_argument(raw_cmd_parts.at(i));
            if (needs_cmd_escaping) {
              // If we're using the cmd.exe trampoline, we'll need to add additional escaping
              escaped_argument = escape_argument_for_cmd(escaped_argument);
            }
            match_replacement += escaped_argument;
          }
          break;

        // Long file path of target
        case L'l':
        case L'd':
        case L'v':
          {
            std::array<WCHAR, MAX_PATH> path;
            std::array<PCWCHAR, 2> other_dirs {working_dir.c_str(), nullptr};

            // PathFindOnPath() is a little gross because it uses the same
            // buffer for input and output, so we need to copy our input
            // into the path array.
            std::wcsncpy(path.data(), raw_target.c_str(), path.size());
            if (path[path.size() - 1] != 0) {
              // The path was so long it was truncated by this copy. We'll
              // assume it was an absolute path (likely) and use it unmodified.
              match_replacement = raw_target;
            }
            // See if we can find the path on our search path or working directory
            else if (PathFindOnPathW(path.data(), other_dirs.data())) {
              match_replacement = std::wstring {path.data()};
            } else {
              // We couldn't find the target, so we'll just hope for the best
              match_replacement = raw_target;
            }
            break;
          }

        // Working directory
        case L'w':
          match_replacement = working_dir;
          break;

        default:
          BOOST_LOG(warning) << "Unsupported argument replacement: %%" << next_char;
          break;
      }

      // Replace the % and following character with the match replacement
      cmd_string.replace(match_pos, 2, match_replacement);

      // Skip beyond the match replacement itself to prevent recursive replacement
      match_pos += match_replacement.size();
    }

    BOOST_LOG(info) << "Resolved user-provided command '"sv << raw_cmd << "' to '"sv << cmd_string << '\'';
    return cmd_string;
  }

  /**
   * @brief Run a command on the users profile.
   *
   * Launches a child process as the user, using the current user's environment and a specific working directory.
   *
   * @param elevated Specify whether to elevate the process.
   * @param interactive Specify whether this will run in a window or hidden.
   * @param cmd The command to run.
   * @param working_dir The working directory for the new process.
   * @param env The environment variables to use for the new process.
   * @param file A file object to redirect the child process's output to (may be `nullptr`).
   * @param ec An error code, set to indicate any errors that occur during the launch process.
   * @param group A pointer to a `bp::group` object to which the new process should belong (may be `nullptr`).
   * @return A `bp::child` object representing the new process, or an empty `bp::child` object if the launch fails.
   */
  bp::child run_command(bool elevated, bool interactive, const std::string &cmd, boost::filesystem::path &working_dir, const bp::environment &env, FILE *file, std::error_code &ec, bp::group *group) {
    std::wstring start_dir = utf_utils::from_utf8(working_dir.string());
    HANDLE job = group ? group->native_handle() : nullptr;
    STARTUPINFOEXW startup_info = create_startup_info(file, job ? &job : nullptr, ec);
    PROCESS_INFORMATION process_info;

    // Clone the environment to create a local copy. Boost.Process (bp) shares the environment with all spawned processes.
    // Since we're going to modify the 'env' variable by merging user-specific environment variables into it,
    // we make a clone to prevent side effects to the shared environment.
    bp::environment cloned_env = env;

    if (ec) {
      // In the event that startup_info failed, return a blank child process.
      return bp::child();
    }

    // Use RAII to ensure the attribute list is freed when we're done with it
    auto attr_list_free = util::fail_guard([list = startup_info.lpAttributeList]() {
      free_proc_thread_attr_list(list);
    });

    DWORD creation_flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_BREAKAWAY_FROM_JOB;

    // Create a new console for interactive processes and use no console for non-interactive processes
    creation_flags |= interactive ? CREATE_NEW_CONSOLE : CREATE_NO_WINDOW;

    // Find the PATH variable in our environment block using a case-insensitive search
    auto sunshine_wenv = boost::this_process::wenvironment();
    std::wstring path_var_name {L"PATH"};
    std::wstring old_path_val;
    auto itr = std::find_if(sunshine_wenv.cbegin(), sunshine_wenv.cend(), [&](const auto &e) {
      return boost::iequals(e.get_name(), path_var_name);
    });
    if (itr != sunshine_wenv.cend()) {
      // Use the existing variable if it exists, since Boost treats these as case-sensitive.
      path_var_name = itr->get_name();
      old_path_val = sunshine_wenv[path_var_name].to_string();
    }

    // Temporarily prepend the specified working directory to PATH to ensure CreateProcess()
    // will (preferentially) find binaries that reside in the working directory.
    sunshine_wenv[path_var_name].assign(start_dir + L";" + old_path_val);

    // Restore the old PATH value for our process when we're done here
    auto restore_path = util::fail_guard([&]() {
      if (old_path_val.empty()) {
        sunshine_wenv[path_var_name].clear();
      } else {
        sunshine_wenv[path_var_name].assign(old_path_val);
      }
    });

    BOOL ret;
    if (is_running_as_system()) {
      // Duplicate the current user's token
      HANDLE user_token = retrieve_users_token(elevated);
      if (!user_token) {
        // Fail the launch rather than risking launching with Sunshine's permissions unmodified.
        ec = std::make_error_code(std::errc::permission_denied);
        return bp::child();
      }

      // Use RAII to ensure the shell token is closed when we're done with it
      auto token_close = util::fail_guard([user_token]() {
        CloseHandle(user_token);
      });

      // Populate env with user-specific environment variables
      if (!merge_user_environment_block(cloned_env, user_token)) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return bp::child();
      }

      // Open the process as the current user account, elevation is handled in the token itself.
      ec = impersonate_current_user(user_token, [&]() {
        std::wstring env_block = create_environment_block(cloned_env);
        std::wstring wcmd = resolve_command_string(cmd, start_dir, user_token, creation_flags);
        ret = CreateProcessAsUserW(user_token, nullptr, (LPWSTR) wcmd.c_str(), nullptr, nullptr, !!(startup_info.StartupInfo.dwFlags & STARTF_USESTDHANDLES), creation_flags, env_block.data(), start_dir.empty() ? nullptr : start_dir.c_str(), (LPSTARTUPINFOW) &startup_info, &process_info);
      });
    }
    // Otherwise, launch the process using CreateProcessW()
    // This will inherit the elevation of whatever the user launched Sunshine with.
    else {
      // Open our current token to resolve environment variables
      HANDLE process_token;
      if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY | TOKEN_DUPLICATE, &process_token)) {
        ec = std::make_error_code(std::errc::permission_denied);
        return bp::child();
      }
      auto token_close = util::fail_guard([process_token]() {
        CloseHandle(process_token);
      });

      // Populate env with user-specific environment variables
      if (!merge_user_environment_block(cloned_env, process_token)) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return bp::child();
      }

      std::wstring env_block = create_environment_block(cloned_env);
      std::wstring wcmd = resolve_command_string(cmd, start_dir, nullptr, creation_flags);
      ret = CreateProcessW(nullptr, (LPWSTR) wcmd.c_str(), nullptr, nullptr, !!(startup_info.StartupInfo.dwFlags & STARTF_USESTDHANDLES), creation_flags, env_block.data(), start_dir.empty() ? nullptr : start_dir.c_str(), (LPSTARTUPINFOW) &startup_info, &process_info);
    }

    // Use the results of the launch to create a bp::child object
    return create_boost_child_from_results(ret, cmd, ec, process_info);
  }

  /**
   * @brief Open a url in the default web browser.
   * @param url The url to open.
   */
  void open_url(const std::string &url) {
    boost::process::v1::environment _env = boost::this_process::environment();
    auto working_dir = boost::filesystem::path();
    std::error_code ec;

    auto child = run_command(false, false, url, working_dir, _env, nullptr, ec, nullptr);
    if (ec) {
      BOOST_LOG(warning) << "Couldn't open url ["sv << url << "]: System: "sv << ec.message();
    } else {
      BOOST_LOG(info) << "Opened url ["sv << url << "]"sv;
      child.detach();
    }
  }

  void adjust_thread_priority(thread_priority_e priority) {
    int win32_priority;

    switch (priority) {
      case thread_priority_e::low:
        win32_priority = THREAD_PRIORITY_BELOW_NORMAL;
        break;
      case thread_priority_e::normal:
        win32_priority = THREAD_PRIORITY_NORMAL;
        break;
      case thread_priority_e::high:
        win32_priority = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
      case thread_priority_e::critical:
        win32_priority = THREAD_PRIORITY_HIGHEST;
        break;
      default:
        BOOST_LOG(error) << "Unknown thread priority: "sv << (int) priority;
        return;
    }

    if (!SetThreadPriority(GetCurrentThread(), win32_priority)) {
      auto winerr = GetLastError();
      BOOST_LOG(warning) << "Unable to set thread priority to "sv << win32_priority << ": "sv << winerr;
    }
  }

  void set_thread_name(std::string_view name) {
    std::wstring wname = utf_utils::from_utf8(std::string {name});
    HRESULT hr = SetThreadDescription(GetCurrentThread(), wname.c_str());
    if (FAILED(hr)) {
      BOOST_LOG(error) << "SetThreadDescription failed: " << hr;
    }
  }

  void streaming_will_start() {
    static std::once_flag load_wlanapi_once_flag;
    std::call_once(load_wlanapi_once_flag, []() {
      // wlanapi.dll is not installed by default on Windows Server, so we load it dynamically
      HMODULE wlanapi = LoadLibraryExA("wlanapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!wlanapi) {
        BOOST_LOG(debug) << "wlanapi.dll is not available on this OS"sv;
        return;
      }

      fn_WlanOpenHandle = (decltype(fn_WlanOpenHandle)) GetProcAddress(wlanapi, "WlanOpenHandle");
      fn_WlanCloseHandle = (decltype(fn_WlanCloseHandle)) GetProcAddress(wlanapi, "WlanCloseHandle");
      fn_WlanFreeMemory = (decltype(fn_WlanFreeMemory)) GetProcAddress(wlanapi, "WlanFreeMemory");
      fn_WlanEnumInterfaces = (decltype(fn_WlanEnumInterfaces)) GetProcAddress(wlanapi, "WlanEnumInterfaces");
      fn_WlanSetInterface = (decltype(fn_WlanSetInterface)) GetProcAddress(wlanapi, "WlanSetInterface");

      if (!fn_WlanOpenHandle || !fn_WlanCloseHandle || !fn_WlanFreeMemory || !fn_WlanEnumInterfaces || !fn_WlanSetInterface) {
        BOOST_LOG(error) << "wlanapi.dll is missing exports?"sv;

        fn_WlanOpenHandle = nullptr;
        fn_WlanCloseHandle = nullptr;
        fn_WlanFreeMemory = nullptr;
        fn_WlanEnumInterfaces = nullptr;
        fn_WlanSetInterface = nullptr;

        FreeLibrary(wlanapi);
        return;
      }
    });

    // Enable MMCSS scheduling for DWM
    DwmEnableMMCSS(true);

    // Reduce timer period to 0.5ms
    if (nt_set_timer_resolution_max()) {
      used_nt_set_timer_resolution = true;
    } else {
      BOOST_LOG(error) << "NtSetTimerResolution() failed, falling back to timeBeginPeriod()";
      timeBeginPeriod(1);
      used_nt_set_timer_resolution = false;
    }

    // Promote ourselves to high priority class
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    // Modify NVIDIA control panel settings again, in case they have been changed externally since sunshine launch
    if (nvprefs_instance.load()) {
      if (!nvprefs_instance.owning_undo_file()) {
        nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
      }
      nvprefs_instance.modify_application_profile();
      nvprefs_instance.modify_global_profile();
      nvprefs_instance.unload();
    }

    // Enable low latency mode on all connected WLAN NICs if wlanapi.dll is available
    if (fn_WlanOpenHandle) {
      DWORD negotiated_version;

      if (fn_WlanOpenHandle(WLAN_API_MAKE_VERSION(2, 0), nullptr, &negotiated_version, &wlan_handle) == ERROR_SUCCESS) {
        PWLAN_INTERFACE_INFO_LIST wlan_interface_list;

        if (fn_WlanEnumInterfaces(wlan_handle, nullptr, &wlan_interface_list) == ERROR_SUCCESS) {
          for (DWORD i = 0; i < wlan_interface_list->dwNumberOfItems; i++) {
            if (wlan_interface_list->InterfaceInfo[i].isState == wlan_interface_state_connected) {
              // Enable media streaming mode for 802.11 wireless interfaces to reduce latency and
              // unnecessary background scanning operations that cause packet loss and jitter.
              //
              // https://docs.microsoft.com/en-us/windows-hardware/drivers/network/oid-wdi-set-connection-quality
              // https://docs.microsoft.com/en-us/previous-versions/windows/hardware/wireless/native-802-11-media-streaming
              BOOL value = TRUE;
              auto error = fn_WlanSetInterface(wlan_handle, &wlan_interface_list->InterfaceInfo[i].InterfaceGuid, wlan_intf_opcode_media_streaming_mode, sizeof(value), &value, nullptr);
              if (error == ERROR_SUCCESS) {
                BOOST_LOG(info) << "WLAN interface "sv << i << " is now in low latency mode"sv;
              }
            }
          }

          fn_WlanFreeMemory(wlan_interface_list);
        } else {
          fn_WlanCloseHandle(wlan_handle, nullptr);
          wlan_handle = nullptr;
        }
      }
    }
    enable_mouse_keys();
  }

  void enable_mouse_keys() {
    // If there is no mouse connected, enable Mouse Keys to force the cursor to appear
    if (!GetSystemMetrics(SM_MOUSEPRESENT)) {
      BOOST_LOG(info) << "A mouse was not detected. Sunshine will enable Mouse Keys while streaming to force the mouse cursor to appear.";

      // Get the current state of Mouse Keys so we can restore it when streaming is over
      previous_mouse_keys_state.cbSize = sizeof(previous_mouse_keys_state);
      if (SystemParametersInfoW(SPI_GETMOUSEKEYS, 0, &previous_mouse_keys_state, 0)) {
        MOUSEKEYS new_mouse_keys_state = {};

        // Enable Mouse Keys
        new_mouse_keys_state.cbSize = sizeof(new_mouse_keys_state);
        new_mouse_keys_state.dwFlags = MKF_MOUSEKEYSON | MKF_AVAILABLE;
        new_mouse_keys_state.iMaxSpeed = 10;
        new_mouse_keys_state.iTimeToMaxSpeed = 1000;
        if (SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &new_mouse_keys_state, 0)) {
          // Remember to restore the previous settings when we stop streaming
          enabled_mouse_keys = true;
        } else {
          auto winerr = GetLastError();
          BOOST_LOG(warning) << "Unable to enable Mouse Keys: "sv << winerr;
        }
      } else {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "Unable to get current state of Mouse Keys: "sv << winerr;
      }
    }
  }

  void streaming_will_stop() {
    // Demote ourselves back to normal priority class
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);

    // End our 0.5ms timer request
    if (used_nt_set_timer_resolution) {
      used_nt_set_timer_resolution = false;
      if (!nt_set_timer_resolution_min()) {
        BOOST_LOG(error) << "nt_set_timer_resolution_min() failed even though nt_set_timer_resolution_max() succeeded";
      }
    } else {
      timeEndPeriod(1);
    }

    // Disable MMCSS scheduling for DWM
    DwmEnableMMCSS(false);

    // Closing our WLAN client handle will undo our optimizations
    if (wlan_handle != nullptr) {
      fn_WlanCloseHandle(wlan_handle, nullptr);
      wlan_handle = nullptr;
    }

    // Restore Mouse Keys back to the previous settings if we turned it on
    if (enabled_mouse_keys) {
      enabled_mouse_keys = false;
      if (!SystemParametersInfoW(SPI_SETMOUSEKEYS, 0, &previous_mouse_keys_state, 0)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "Unable to restore original state of Mouse Keys: "sv << winerr;
      }
    }
  }

  void restart_on_exit() {
    STARTUPINFOEXW startup_info {};
    startup_info.StartupInfo.cb = sizeof(startup_info);

    WCHAR executable[MAX_PATH];
    if (GetModuleFileNameW(nullptr, executable, ARRAYSIZE(executable)) == 0) {
      auto winerr = GetLastError();
      BOOST_LOG(fatal) << "Failed to get Sunshine path: "sv << winerr;
      return;
    }

    PROCESS_INFORMATION process_info;
    if (!CreateProcessW(executable, GetCommandLineW(), nullptr, nullptr, false, CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, nullptr, nullptr, (LPSTARTUPINFOW) &startup_info, &process_info)) {
      auto winerr = GetLastError();
      BOOST_LOG(fatal) << "Unable to restart Sunshine: "sv << winerr;
      return;
    }

    CloseHandle(process_info.hProcess);
    CloseHandle(process_info.hThread);
  }

  void restart() {
    // If we're running standalone, we have to respawn ourselves via CreateProcess().
    // If we're running from the service, we should just exit and let it respawn us.
    if (GetConsoleWindow() != nullptr) {
      // Avoid racing with the new process by waiting until we're exiting to start it.
      atexit(restart_on_exit);
    }

    // We use an async exit call here because we can't block the HTTP thread or we'll hang shutdown.
    lifetime::exit_sunshine(0, true);
  }

  /**
   * @brief Stores state while enumerating top-level Windows windows.
   */
  struct enum_wnd_context_t {
    std::set<DWORD> process_ids;  ///< Process ids.
    bool requested_exit;  ///< Whether a close request was observed while enumerating windows.
  };

  static BOOL CALLBACK prgrp_enum_windows(HWND hwnd, LPARAM lParam) {
    auto enum_ctx = (enum_wnd_context_t *) lParam;

    // Find the owner PID of this window
    DWORD wnd_process_id;
    if (!GetWindowThreadProcessId(hwnd, &wnd_process_id)) {
      // Continue enumeration
      return TRUE;
    }

    // Check if this window is owned by a process we want to terminate
    if (enum_ctx->process_ids.find(wnd_process_id) != enum_ctx->process_ids.end()) {
      // Send an async WM_CLOSE message to this window
      if (SendNotifyMessageW(hwnd, WM_CLOSE, 0, 0)) {
        BOOST_LOG(debug) << "Sent WM_CLOSE to PID: "sv << wnd_process_id;
        enum_ctx->requested_exit = true;
      } else {
        auto error = GetLastError();
        BOOST_LOG(warning) << "Failed to send WM_CLOSE to PID ["sv << wnd_process_id << "]: " << error;
      }
    }

    // Continue enumeration
    return TRUE;
  }

  bool request_process_group_exit(std::uintptr_t native_handle) {
    auto job_handle = (HANDLE) native_handle;

    // Get list of all processes in our job object
    bool success;
    DWORD required_length = sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST);
    auto process_id_list = (PJOBOBJECT_BASIC_PROCESS_ID_LIST) calloc(1, required_length);
    auto fg = util::fail_guard([&process_id_list]() {
      free(process_id_list);
    });
    while (!(success = QueryInformationJobObject(job_handle, JobObjectBasicProcessIdList, process_id_list, required_length, &required_length)) &&
           GetLastError() == ERROR_MORE_DATA) {
      free(process_id_list);
      process_id_list = (PJOBOBJECT_BASIC_PROCESS_ID_LIST) calloc(1, required_length);
      if (!process_id_list) {
        return false;
      }
    }

    if (!success) {
      auto err = GetLastError();
      BOOST_LOG(warning) << "Failed to enumerate processes in group: "sv << err;
      return false;
    } else if (process_id_list->NumberOfProcessIdsInList == 0) {
      // If all processes are already dead, treat it as a success
      return true;
    }

    enum_wnd_context_t enum_ctx = {};
    enum_ctx.requested_exit = false;
    for (DWORD i = 0; i < process_id_list->NumberOfProcessIdsInList; i++) {
      enum_ctx.process_ids.emplace(process_id_list->ProcessIdList[i]);
    }

    // Enumerate all windows belonging to processes in the list
    EnumWindows(prgrp_enum_windows, (LPARAM) &enum_ctx);

    // Return success if we told at least one window to close
    return enum_ctx.requested_exit;
  }

  bool process_group_running(std::uintptr_t native_handle) {
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting_info;

    if (!QueryInformationJobObject((HANDLE) native_handle, JobObjectBasicAccountingInformation, &accounting_info, sizeof(accounting_info), nullptr)) {
      auto err = GetLastError();
      BOOST_LOG(error) << "Failed to get job accounting info: "sv << err;
      return false;
    }

    return accounting_info.ActiveProcesses != 0;
  }

  SOCKADDR_IN to_sockaddr(boost::asio::ip::address_v4 address, uint16_t port) {
    SOCKADDR_IN saddr_v4 = {};

    saddr_v4.sin_family = AF_INET;
    saddr_v4.sin_port = htons(port);

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v4.sin_addr, addr_bytes.data(), sizeof(saddr_v4.sin_addr));

    return saddr_v4;
  }

  SOCKADDR_IN6 to_sockaddr(boost::asio::ip::address_v6 address, uint16_t port) {
    SOCKADDR_IN6 saddr_v6 = {};

    saddr_v6.sin6_family = AF_INET6;
    saddr_v6.sin6_port = htons(port);
    saddr_v6.sin6_scope_id = address.scope_id();

    auto addr_bytes = address.to_bytes();
    memcpy(&saddr_v6.sin6_addr, addr_bytes.data(), sizeof(saddr_v6.sin6_addr));

    return saddr_v6;
  }

  // Use UDP segmentation offload if it is supported by the OS. If the NIC is capable, this will use
  // hardware acceleration to reduce CPU usage. Support for USO was introduced in Windows 10 20H1.
  bool send_batch(batched_send_info_t &send_info) {
    WSAMSG msg;

    // Convert the target address into a SOCKADDR
    SOCKADDR_IN taddr_v4;
    SOCKADDR_IN6 taddr_v6;
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v6;
      msg.namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v4;
      msg.namelen = sizeof(taddr_v4);
    }

    auto const max_bufs_per_msg = send_info.payload_buffers.size() + (send_info.headers ? 1 : 0);

    std::vector<WSABUF> bufs((send_info.headers ? send_info.block_count : 1) * max_bufs_per_msg);
    DWORD bufcount = 0;
    if (send_info.headers) {
      // Interleave buffers for headers and payloads
      for (auto i = 0; i < send_info.block_count; i++) {
        bufs[bufcount].buf = (char *) &send_info.headers[(send_info.block_offset + i) * send_info.header_size];
        bufs[bufcount].len = send_info.header_size;
        bufcount++;
        auto payload_desc = send_info.buffer_for_payload_offset((send_info.block_offset + i) * send_info.payload_size);
        bufs[bufcount].buf = (char *) payload_desc.buffer;
        bufs[bufcount].len = send_info.payload_size;
        bufcount++;
      }
    } else {
      // Translate buffer descriptors into WSABUFs
      auto payload_offset = send_info.block_offset * send_info.payload_size;
      auto payload_length = payload_offset + (send_info.block_count * send_info.payload_size);
      while (payload_offset < payload_length) {
        auto payload_desc = send_info.buffer_for_payload_offset(payload_offset);
        bufs[bufcount].buf = (char *) payload_desc.buffer;
        bufs[bufcount].len = std::min(payload_desc.size, payload_length - payload_offset);
        payload_offset += bufs[bufcount].len;
        bufcount++;
      }
    }

    msg.lpBuffers = bufs.data();
    msg.dwBufferCount = bufcount;
    msg.dwFlags = 0;

    // At most, one DWORD option and one PKTINFO option
    char cmbuf[WSA_CMSG_SPACE(sizeof(DWORD)) + std::max(WSA_CMSG_SPACE(sizeof(IN6_PKTINFO)), WSA_CMSG_SPACE(sizeof(IN_PKTINFO)))] = {};
    ULONG cmbuflen = 0;

    msg.Control.buf = cmbuf;
    msg.Control.len = sizeof(cmbuf);

    auto cm = WSA_CMSG_FIRSTHDR(&msg);
    if (send_info.source_address.is_v6()) {
      IN6_PKTINFO pktInfo;

      SOCKADDR_IN6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IPV6;
      cm->cmsg_type = IPV6_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    } else {
      IN_PKTINFO pktInfo;

      SOCKADDR_IN saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_addr = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IP;
      cm->cmsg_type = IP_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    }

    if (send_info.block_count > 1) {
      cmbuflen += WSA_CMSG_SPACE(sizeof(DWORD));

      cm = WSA_CMSG_NXTHDR(&msg, cm);
      cm->cmsg_level = IPPROTO_UDP;
      cm->cmsg_type = UDP_SEND_MSG_SIZE;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(DWORD));
      *((DWORD *) WSA_CMSG_DATA(cm)) = send_info.header_size + send_info.payload_size;
    }

    msg.Control.len = cmbuflen;

    // If USO is not supported, this will fail and the caller will fall back to unbatched sends.
    DWORD bytes_sent;
    return WSASendMsg((SOCKET) send_info.native_socket, &msg, 0, &bytes_sent, nullptr, nullptr) != SOCKET_ERROR;
  }

  bool send(send_info_t &send_info) {
    WSAMSG msg;

    // Convert the target address into a SOCKADDR
    SOCKADDR_IN taddr_v4;
    SOCKADDR_IN6 taddr_v6;
    if (send_info.target_address.is_v6()) {
      taddr_v6 = to_sockaddr(send_info.target_address.to_v6(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v6;
      msg.namelen = sizeof(taddr_v6);
    } else {
      taddr_v4 = to_sockaddr(send_info.target_address.to_v4(), send_info.target_port);

      msg.name = (PSOCKADDR) &taddr_v4;
      msg.namelen = sizeof(taddr_v4);
    }

    WSABUF bufs[2];
    DWORD bufcount = 0;
    if (send_info.header) {
      bufs[bufcount].buf = (char *) send_info.header;
      bufs[bufcount].len = send_info.header_size;
      bufcount++;
    }
    bufs[bufcount].buf = (char *) send_info.payload;
    bufs[bufcount].len = send_info.payload_size;
    bufcount++;

    msg.lpBuffers = bufs;
    msg.dwBufferCount = bufcount;
    msg.dwFlags = 0;

    char cmbuf[std::max(WSA_CMSG_SPACE(sizeof(IN6_PKTINFO)), WSA_CMSG_SPACE(sizeof(IN_PKTINFO)))] = {};
    ULONG cmbuflen = 0;

    msg.Control.buf = cmbuf;
    msg.Control.len = sizeof(cmbuf);

    auto cm = WSA_CMSG_FIRSTHDR(&msg);
    if (send_info.source_address.is_v6()) {
      IN6_PKTINFO pktInfo;

      SOCKADDR_IN6 saddr_v6 = to_sockaddr(send_info.source_address.to_v6(), 0);
      pktInfo.ipi6_addr = saddr_v6.sin6_addr;
      pktInfo.ipi6_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IPV6;
      cm->cmsg_type = IPV6_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    } else {
      IN_PKTINFO pktInfo;

      SOCKADDR_IN saddr_v4 = to_sockaddr(send_info.source_address.to_v4(), 0);
      pktInfo.ipi_addr = saddr_v4.sin_addr;
      pktInfo.ipi_ifindex = 0;

      cmbuflen += WSA_CMSG_SPACE(sizeof(pktInfo));

      cm->cmsg_level = IPPROTO_IP;
      cm->cmsg_type = IP_PKTINFO;
      cm->cmsg_len = WSA_CMSG_LEN(sizeof(pktInfo));
      memcpy(WSA_CMSG_DATA(cm), &pktInfo, sizeof(pktInfo));
    }

    msg.Control.len = cmbuflen;

    DWORD bytes_sent;
    if (WSASendMsg((SOCKET) send_info.native_socket, &msg, 0, &bytes_sent, nullptr, nullptr) == SOCKET_ERROR) {
      auto winerr = WSAGetLastError();
      BOOST_LOG(warning) << "WSASendMsg() failed: "sv << winerr;
      return false;
    }

    return true;
  }

  /**
   * @brief Owns platform QoS state that is restored during cleanup.
   */
  class qos_t: public deinit_t {
  public:
    /**
     * @brief Store a Windows QoS flow ID for cleanup on destruction.
     *
     * @param flow_id Flow ID.
     */
    qos_t(QOS_FLOWID flow_id):
        flow_id(flow_id) {
    }

    virtual ~qos_t() {
      if (!fn_QOSRemoveSocketFromFlow(qos_handle, (SOCKET) nullptr, flow_id, 0)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "QOSRemoveSocketFromFlow() failed: "sv << winerr;
      }
    }

  private:
    QOS_FLOWID flow_id;
  };

  /**
   * @brief Enables QoS on the given socket for traffic to the specified destination.
   */
  std::unique_ptr<deinit_t> enable_socket_qos(uintptr_t native_socket, boost::asio::ip::address &address, uint16_t port, qos_data_type_e data_type, bool dscp_tagging) {
    SOCKADDR_IN saddr_v4;
    SOCKADDR_IN6 saddr_v6;
    PSOCKADDR dest_addr;
    bool using_connect_hack = false;

    // Windows doesn't support any concept of traffic priority without DSCP tagging
    if (!dscp_tagging) {
      return nullptr;
    }

    static std::once_flag load_qwave_once_flag;
    std::call_once(load_qwave_once_flag, []() {
      // qWAVE is not installed by default on Windows Server, so we load it dynamically
      HMODULE qwave = LoadLibraryExA("qwave.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!qwave) {
        BOOST_LOG(debug) << "qwave.dll is not available on this OS"sv;
        return;
      }

      fn_QOSCreateHandle = (decltype(fn_QOSCreateHandle)) GetProcAddress(qwave, "QOSCreateHandle");
      fn_QOSAddSocketToFlow = (decltype(fn_QOSAddSocketToFlow)) GetProcAddress(qwave, "QOSAddSocketToFlow");
      fn_QOSRemoveSocketFromFlow = (decltype(fn_QOSRemoveSocketFromFlow)) GetProcAddress(qwave, "QOSRemoveSocketFromFlow");

      if (!fn_QOSCreateHandle || !fn_QOSAddSocketToFlow || !fn_QOSRemoveSocketFromFlow) {
        BOOST_LOG(error) << "qwave.dll is missing exports?"sv;

        fn_QOSCreateHandle = nullptr;
        fn_QOSAddSocketToFlow = nullptr;
        fn_QOSRemoveSocketFromFlow = nullptr;

        FreeLibrary(qwave);
        return;
      }

      QOS_VERSION qos_version {1, 0};
      if (!fn_QOSCreateHandle(&qos_version, &qos_handle)) {
        auto winerr = GetLastError();
        BOOST_LOG(warning) << "QOSCreateHandle() failed: "sv << winerr;
        return;
      }
    });

    // If qWAVE is unavailable, just return
    if (!fn_QOSAddSocketToFlow || !qos_handle) {
      return nullptr;
    }

    auto disconnect_fg = util::fail_guard([&]() {
      if (using_connect_hack) {
        SOCKADDR_IN6 empty = {};
        empty.sin6_family = AF_INET6;
        if (connect((SOCKET) native_socket, (PSOCKADDR) &empty, sizeof(empty)) < 0) {
          auto wsaerr = WSAGetLastError();
          BOOST_LOG(error) << "qWAVE dual-stack workaround failed: "sv << wsaerr;
        }
      }
    });

    if (address.is_v6()) {
      auto address_v6 = address.to_v6();

      saddr_v6 = to_sockaddr(address_v6, port);
      dest_addr = (PSOCKADDR) &saddr_v6;

      // qWAVE doesn't properly support IPv4-mapped IPv6 addresses, nor does it
      // correctly support IPv4 addresses on a dual-stack socket (despite MSDN's
      // claims to the contrary). To get proper QoS tagging when hosting in dual
      // stack mode, we will temporarily connect() the socket to allow qWAVE to
      // successfully initialize a flow, then disconnect it again so WSASendMsg()
      // works later on.
      if (address_v6.is_v4_mapped()) {
        if (connect((SOCKET) native_socket, (PSOCKADDR) &saddr_v6, sizeof(saddr_v6)) < 0) {
          auto wsaerr = WSAGetLastError();
          BOOST_LOG(error) << "qWAVE dual-stack workaround failed: "sv << wsaerr;
        } else {
          BOOST_LOG(debug) << "Using qWAVE connect() workaround for QoS tagging"sv;
          using_connect_hack = true;
          dest_addr = nullptr;
        }
      }
    } else {
      saddr_v4 = to_sockaddr(address.to_v4(), port);
      dest_addr = (PSOCKADDR) &saddr_v4;
    }

    QOS_TRAFFIC_TYPE traffic_type;
    switch (data_type) {
      case qos_data_type_e::audio:
        traffic_type = QOSTrafficTypeVoice;
        break;
      case qos_data_type_e::video:
        traffic_type = QOSTrafficTypeAudioVideo;
        break;
      default:
        BOOST_LOG(error) << "Unknown traffic type: "sv << (int) data_type;
        return nullptr;
    }

    QOS_FLOWID flow_id = 0;
    if (!fn_QOSAddSocketToFlow(qos_handle, (SOCKET) native_socket, dest_addr, traffic_type, QOS_NON_ADAPTIVE_FLOW, &flow_id)) {
      auto winerr = GetLastError();
      BOOST_LOG(warning) << "QOSAddSocketToFlow() failed: "sv << winerr;
      return nullptr;
    }

    return std::make_unique<qos_t>(flow_id);
  }

  /**
   * @brief Read the current Windows high-resolution performance counter.
   */
  int64_t qpc_counter() {
    LARGE_INTEGER performance_counter;
    if (QueryPerformanceCounter(&performance_counter)) {
      return performance_counter.QuadPart;
    }
    return 0;
  }

  /**
   * @brief Convert the difference between two QPC readings to nanoseconds.
   */
  std::chrono::nanoseconds qpc_time_difference(int64_t performance_counter1, int64_t performance_counter2) {
    auto get_frequency = []() {
      LARGE_INTEGER frequency;
      frequency.QuadPart = 0;
      QueryPerformanceFrequency(&frequency);
      return frequency.QuadPart;
    };
    static const double frequency = get_frequency();
    if (frequency) {
      return std::chrono::nanoseconds((int64_t) ((performance_counter1 - performance_counter2) * frequency / std::nano::den));
    }
    return {};
  }

  std::string get_host_name() {
    WCHAR hostname[256];
    if (GetHostNameW(hostname, ARRAYSIZE(hostname)) == SOCKET_ERROR) {
      BOOST_LOG(error) << "GetHostNameW() failed: "sv << WSAGetLastError();
      return "Sunshine"s;
    }
    return utf_utils::to_utf8(hostname);
  }

  /**
   * @brief Implements the high-precision timer using Win32 waitable timers.
   */
  class win32_high_precision_timer: public high_precision_timer {
  public:
    win32_high_precision_timer() {
      // Use CREATE_WAITABLE_TIMER_HIGH_RESOLUTION if supported (Windows 10 1809+)
      timer = CreateWaitableTimerEx(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
      if (!timer) {
        timer = CreateWaitableTimerEx(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
        if (!timer) {
          BOOST_LOG(error) << "Unable to create high_precision_timer, CreateWaitableTimerEx() failed: " << GetLastError();
        }
      }
    }

    ~win32_high_precision_timer() {
      if (timer) {
        CloseHandle(timer);
      }
    }

    void sleep_for(const std::chrono::nanoseconds &duration) override {
      if (!timer) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with uninitialized timer";
        return;
      }
      if (duration < 0s) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with negative duration";
        return;
      }
      if (duration > 5s) {
        BOOST_LOG(error) << "Attempting high_precision_timer::sleep_for() with unexpectedly large duration (>5s)";
        return;
      }

      LARGE_INTEGER due_time;
      due_time.QuadPart = duration.count() / -100;
      SetWaitableTimer(timer, &due_time, 0, nullptr, nullptr, false);
      WaitForSingleObject(timer, INFINITE);
    }

    operator bool() override {
      return timer != nullptr;
    }

  private:
    HANDLE timer = nullptr;
  };

  std::unique_ptr<high_precision_timer> create_high_precision_timer() {
    return std::make_unique<win32_high_precision_timer>();
  }

  namespace {
    constexpr std::uint32_t clipboard_identity_magic = 0x32434C4D;  // "MLC2"
    constexpr std::size_t clipboard_max_host_bytes = 32ULL * 1024ULL * 1024ULL;
    constexpr std::size_t clipboard_max_bitmap_bytes =
      sizeof(BITMAPV5HEADER) + 4ULL * LI_CLIPBOARD_MAX_IMAGE_PIXELS;

#pragma pack(push, 1)

    struct clipboard_identity_t {
      std::uint32_t magic;
      std::uint8_t mime_type;
      std::uint8_t reserved[3];
      std::uint64_t origin_id;
      std::uint64_t item_id;
    };

#pragma pack(pop)

    UINT clipboard_png_format() {
      static const UINT format = RegisterClipboardFormatW(L"PNG");
      return format;
    }

    UINT clipboard_identity_format() {
      static const UINT format = RegisterClipboardFormatW(L"MoonlightClipboardIdentityV2");
      return format;
    }

    bool open_clipboard_with_retry() {
      for (int attempt = 0; attempt < 5; ++attempt) {
        if (OpenClipboard(nullptr)) {
          return true;
        }
        Sleep(2);
      }
      return false;
    }

    class clipboard_wic_context_t {
    public:
      clipboard_wic_context_t() {
        const HRESULT initialize_result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(initialize_result)) {
          uninitialize_ = true;
        } else if (initialize_result != RPC_E_CHANGED_MODE) {
          return;
        }

        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory, reinterpret_cast<void **>(&factory_));
      }

      ~clipboard_wic_context_t() {
        if (factory_) {
          factory_->Release();
        }
        if (uninitialize_) {
          CoUninitialize();
        }
      }

      explicit operator bool() const {
        return factory_ != nullptr;
      }

      IWICImagingFactory *factory() const {
        return factory_;
      }

    private:
      bool uninitialize_ {};
      IWICImagingFactory *factory_ {};
    };

    bool png_to_dibv5(const std::vector<std::uint8_t> &png, std::vector<std::uint8_t> &dib) {
      if (png.empty() || png.size() > clipboard_max_host_bytes ||
          !LiIsValidClipboardPngHeader(png.data(), png.size())) {
        return false;
      }

      clipboard_wic_context_t wic;
      if (!wic) {
        return false;
      }

      IStream *stream = SHCreateMemStream(png.data(), static_cast<UINT>(png.size()));
      if (!stream) {
        return false;
      }
      auto release_stream = util::fail_guard([stream]() {
        stream->Release();
      });

      IWICBitmapDecoder *decoder = nullptr;
      if (FAILED(wic.factory()->CreateDecoderFromStream(
            stream,
            nullptr,
            WICDecodeMetadataCacheOnLoad,
            &decoder
          ))) {
        return false;
      }
      auto release_decoder = util::fail_guard([decoder]() {
        decoder->Release();
      });

      IWICBitmapFrameDecode *frame = nullptr;
      if (FAILED(decoder->GetFrame(0, &frame))) {
        return false;
      }
      auto release_frame = util::fail_guard([frame]() {
        frame->Release();
      });

      UINT width;
      UINT height;
      if (FAILED(frame->GetSize(&width, &height)) ||
          width == 0 ||
          height == 0 ||
          static_cast<std::uint64_t>(width) * height > LI_CLIPBOARD_MAX_IMAGE_PIXELS) {
        return false;
      }

      IWICFormatConverter *converter = nullptr;
      if (FAILED(wic.factory()->CreateFormatConverter(&converter))) {
        return false;
      }
      auto release_converter = util::fail_guard([converter]() {
        converter->Release();
      });

      if (FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return false;
      }

      const std::uint64_t stride = static_cast<std::uint64_t>(width) * 4;
      const std::uint64_t image_bytes = stride * height;
      if (image_bytes > clipboard_max_bitmap_bytes - sizeof(BITMAPV5HEADER)) {
        return false;
      }

      dib.assign(sizeof(BITMAPV5HEADER) + static_cast<std::size_t>(image_bytes), 0);
      auto header = reinterpret_cast<BITMAPV5HEADER *>(dib.data());
      header->bV5Size = sizeof(BITMAPV5HEADER);
      header->bV5Width = static_cast<LONG>(width);
      header->bV5Height = -static_cast<LONG>(height);
      header->bV5Planes = 1;
      header->bV5BitCount = 32;
      header->bV5Compression = BI_BITFIELDS;
      header->bV5SizeImage = static_cast<DWORD>(image_bytes);
      header->bV5RedMask = 0x00FF0000;
      header->bV5GreenMask = 0x0000FF00;
      header->bV5BlueMask = 0x000000FF;
      header->bV5AlphaMask = 0xFF000000;
      header->bV5CSType = lcs_srgb_signature;
      header->bV5Intent = LCS_GM_IMAGES;

      return SUCCEEDED(converter->CopyPixels(
        nullptr,
        static_cast<UINT>(stride),
        static_cast<UINT>(image_bytes),
        dib.data() + sizeof(BITMAPV5HEADER)
      ));
    }

    bool dibv5_to_png(std::vector<std::uint8_t> &png) {
      HANDLE handle = GetClipboardData(CF_DIBV5);
      if (!handle) {
        return false;
      }

      const SIZE_T dib_size = GlobalSize(handle);
      if (dib_size < sizeof(BITMAPV5HEADER) || dib_size > clipboard_max_bitmap_bytes) {
        return false;
      }

      auto data = static_cast<const std::uint8_t *>(GlobalLock(handle));
      if (!data) {
        return false;
      }
      auto unlock = util::fail_guard([handle]() {
        GlobalUnlock(handle);
      });

      auto header = reinterpret_cast<const BITMAPV5HEADER *>(data);
      const std::int64_t signed_height = header->bV5Height;
      const std::uint64_t width = header->bV5Width;
      const std::uint64_t height = signed_height < 0 ? -signed_height : signed_height;
      if (header->bV5Size != sizeof(BITMAPV5HEADER) ||
          header->bV5Width <= 0 ||
          height == 0 ||
          header->bV5Planes != 1 ||
          header->bV5BitCount != 32 ||
          (header->bV5Compression != BI_RGB &&
           header->bV5Compression != BI_BITFIELDS) ||
          (header->bV5Compression == BI_BITFIELDS &&
           (header->bV5RedMask != 0x00FF0000 ||
            header->bV5GreenMask != 0x0000FF00 ||
            header->bV5BlueMask != 0x000000FF ||
            (header->bV5AlphaMask != 0 && header->bV5AlphaMask != 0xFF000000))) ||
          width * height > LI_CLIPBOARD_MAX_IMAGE_PIXELS) {
        return false;
      }

      const std::uint64_t stride = width * 4;
      const std::uint64_t image_bytes = stride * height;
      if (image_bytes > dib_size - sizeof(BITMAPV5HEADER)) {
        return false;
      }

      const std::uint8_t *source = data + sizeof(BITMAPV5HEADER);
      std::vector<std::uint8_t> top_down;
      if (signed_height > 0) {
        top_down.resize(static_cast<std::size_t>(image_bytes));
        for (std::uint64_t row = 0; row < height; ++row) {
          std::memcpy(top_down.data() + row * stride, source + (height - row - 1) * stride, static_cast<std::size_t>(stride));
        }
        source = top_down.data();
      }

      clipboard_wic_context_t wic;
      if (!wic) {
        return false;
      }

      IWICBitmap *bitmap = nullptr;
      if (FAILED(wic.factory()->CreateBitmapFromMemory(
            static_cast<UINT>(width),
            static_cast<UINT>(height),
            GUID_WICPixelFormat32bppBGRA,
            static_cast<UINT>(stride),
            static_cast<UINT>(image_bytes),
            const_cast<BYTE *>(source),
            &bitmap
          ))) {
        return false;
      }
      auto release_bitmap = util::fail_guard([bitmap]() {
        bitmap->Release();
      });

      IStream *stream = nullptr;
      if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) {
        return false;
      }
      auto release_stream = util::fail_guard([stream]() {
        stream->Release();
      });

      IWICBitmapEncoder *encoder = nullptr;
      if (FAILED(wic.factory()->CreateEncoder(
            GUID_ContainerFormatPng,
            nullptr,
            &encoder
          ))) {
        return false;
      }
      auto release_encoder = util::fail_guard([encoder]() {
        encoder->Release();
      });
      if (FAILED(encoder->Initialize(stream, WICBitmapEncoderNoCache))) {
        return false;
      }

      IWICBitmapFrameEncode *frame = nullptr;
      IPropertyBag2 *properties = nullptr;
      if (FAILED(encoder->CreateNewFrame(&frame, &properties))) {
        return false;
      }
      auto release_properties = util::fail_guard([properties]() {
        if (properties) {
          properties->Release();
        }
      });
      auto release_frame = util::fail_guard([frame]() {
        frame->Release();
      });

      WICPixelFormatGUID pixel_format = GUID_WICPixelFormat32bppBGRA;
      if (FAILED(frame->Initialize(properties)) ||
          FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height))) ||
          FAILED(frame->SetPixelFormat(&pixel_format)) ||
          !IsEqualGUID(pixel_format, GUID_WICPixelFormat32bppBGRA) ||
          FAILED(frame->WriteSource(bitmap, nullptr)) ||
          FAILED(frame->Commit()) ||
          FAILED(encoder->Commit())) {
        return false;
      }

      HGLOBAL output_handle = nullptr;
      if (FAILED(GetHGlobalFromStream(stream, &output_handle)) || !output_handle) {
        return false;
      }
      const SIZE_T output_size = GlobalSize(output_handle);
      if (output_size == 0 || output_size > clipboard_max_host_bytes) {
        return false;
      }
      auto output = static_cast<const std::uint8_t *>(GlobalLock(output_handle));
      if (!output) {
        return false;
      }
      auto unlock_output = util::fail_guard([output_handle]() {
        GlobalUnlock(output_handle);
      });

      png.assign(output, output + output_size);
      return LiIsValidClipboardPngHeader(png.data(), png.size());
    }

    bool copy_global_memory(UINT format, std::vector<std::uint8_t> &data) {
      HANDLE handle = GetClipboardData(format);
      if (!handle) {
        return false;
      }

      const SIZE_T size = GlobalSize(handle);
      if (size == 0 || size > clipboard_max_host_bytes) {
        return false;
      }

      auto bytes = static_cast<const std::uint8_t *>(GlobalLock(handle));
      if (!bytes) {
        return false;
      }
      auto unlock = util::fail_guard([handle]() {
        GlobalUnlock(handle);
      });

      data.assign(bytes, bytes + size);
      return true;
    }

    bool set_global_clipboard_data(UINT format, const void *data, std::size_t size) {
      HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
      if (!memory) {
        return false;
      }

      void *destination = GlobalLock(memory);
      if (!destination) {
        GlobalFree(memory);
        return false;
      }
      std::memcpy(destination, data, size);
      GlobalUnlock(memory);

      if (!SetClipboardData(format, memory)) {
        GlobalFree(memory);
        return false;
      }
      return true;
    }

    void read_clipboard_identity(clipboard_content_t &content) {
      HANDLE handle = GetClipboardData(clipboard_identity_format());
      if (!handle || GlobalSize(handle) != sizeof(clipboard_identity_t)) {
        return;
      }

      auto identity = static_cast<const clipboard_identity_t *>(GlobalLock(handle));
      if (!identity) {
        return;
      }
      auto unlock = util::fail_guard([handle]() {
        GlobalUnlock(handle);
      });

      if (identity->magic == clipboard_identity_magic &&
          identity->mime_type == content.mime_type &&
          identity->origin_id != 0 &&
          identity->item_id != 0) {
        content.origin_id = identity->origin_id;
        content.item_id = identity->item_id;
      }
    }
  }  // namespace

  std::uint8_t clipboard_capabilities() {
    return LI_CLIPBOARD_CAP_TEXT |
           LI_CLIPBOARD_CAP_PNG |
           LI_CLIPBOARD_CAP_BLOB |
           LI_CLIPBOARD_CAP_FILES |
           LI_CLIPBOARD_CAP_FILE_STREAMS;
  }

  std::uint64_t clipboard_sequence() {
    return GetClipboardSequenceNumber();
  }

  bool get_clipboard_content(std::uint8_t allowed_capabilities, clipboard_content_t &content) {
    content = {};

    if ((allowed_capabilities & LI_CLIPBOARD_CAP_FILES) != 0) {
      const auto file_result = windows::get_file_clipboard_paths(content.paths);
      if (file_result == windows::file_clipboard_result::files) {
        content.mime_type = LI_CLIPBOARD_MIME_FILE_OFFER;
        return true;
      }
      if (file_result == windows::file_clipboard_result::unavailable) {
        return false;
      }
    }

    if (!open_clipboard_with_retry()) {
      BOOST_LOG(debug) << "Failed to open clipboard for reading";
      return false;
    }
    auto close_clipboard = util::fail_guard([]() {
      CloseClipboard();
    });

    if ((allowed_capabilities & LI_CLIPBOARD_CAP_PNG) != 0 &&
        IsClipboardFormatAvailable(clipboard_png_format())) {
      if (!copy_global_memory(clipboard_png_format(), content.data) ||
          !LiIsValidClipboardPngHeader(content.data.data(), content.data.size())) {
        content.data.clear();
      } else {
        content.mime_type = LI_CLIPBOARD_MIME_PNG;
        read_clipboard_identity(content);
        return true;
      }
    }

    if ((allowed_capabilities & LI_CLIPBOARD_CAP_PNG) != 0 &&
        IsClipboardFormatAvailable(CF_DIBV5) &&
        dibv5_to_png(content.data)) {
      content.mime_type = LI_CLIPBOARD_MIME_PNG;
      read_clipboard_identity(content);
      return true;
    }

    if ((allowed_capabilities & LI_CLIPBOARD_CAP_TEXT) == 0 ||
        !IsClipboardFormatAvailable(CF_UNICODETEXT)) {
      return false;
    }

    HANDLE handle = GetClipboardData(CF_UNICODETEXT);
    if (!handle) {
      return false;
    }

    const SIZE_T byte_size = GlobalSize(handle);
    if (byte_size < sizeof(wchar_t) ||
        byte_size > (LI_CLIPBOARD_MAX_TEXT_BYTES + 1ULL) * sizeof(wchar_t) ||
        byte_size % sizeof(wchar_t) != 0) {
      return false;
    }

    auto text = static_cast<const wchar_t *>(GlobalLock(handle));
    if (!text) {
      BOOST_LOG(debug) << "Failed to lock clipboard text";
      return false;
    }
    auto unlock = util::fail_guard([handle]() {
      GlobalUnlock(handle);
    });

    const std::size_t max_characters = byte_size / sizeof(wchar_t);
    const wchar_t *terminator = std::find(text, text + max_characters, L'\0');
    if (terminator == text + max_characters) {
      return false;
    }

    try {
      auto utf8 = utf_utils::to_utf8(std::wstring(text, terminator));
      if (utf8.size() > LI_CLIPBOARD_MAX_TEXT_BYTES ||
          !LiIsValidUtf8ClipboardText(reinterpret_cast<const std::uint8_t *>(utf8.data()), utf8.size())) {
        return false;
      }
      content.mime_type = LI_CLIPBOARD_MIME_TEXT_UTF8;
      content.data.assign(utf8.begin(), utf8.end());
      read_clipboard_identity(content);
      return true;
    } catch (const std::exception &error) {
      BOOST_LOG(debug) << "Failed to convert clipboard text: " << error.what();
      return false;
    }
  }

  bool set_clipboard_content(const clipboard_content_t &content) {
    if (content.origin_id == 0 || content.item_id == 0) {
      return false;
    }

    if (content.mime_type == LI_CLIPBOARD_MIME_FILE_OFFER) {
      if (content.file_transfer_id.empty()) {
        return false;
      }
      return windows::set_virtual_file_clipboard(
        content.file_transfer_id,
        content.origin_id,
        content.item_id
      );
    }

    std::vector<std::uint8_t> dibv5;
    if (content.mime_type == LI_CLIPBOARD_MIME_PNG &&
        content.data.size() <= clipboard_max_host_bytes &&
        LiIsValidClipboardPngHeader(content.data.data(), content.data.size())) {
      png_to_dibv5(content.data, dibv5);
    }

    if (!open_clipboard_with_retry()) {
      BOOST_LOG(debug) << "Failed to open clipboard for writing";
      return false;
    }
    auto close_clipboard = util::fail_guard([]() {
      CloseClipboard();
    });

    if (!EmptyClipboard()) {
      BOOST_LOG(warning) << "Failed to empty clipboard";
      return false;
    }

    bool content_written = false;
    if (content.mime_type == LI_CLIPBOARD_MIME_TEXT_UTF8 &&
        content.data.size() <= LI_CLIPBOARD_MAX_TEXT_BYTES &&
        LiIsValidUtf8ClipboardText(content.data.data(), content.data.size())) {
      try {
        std::string utf8(content.data.begin(), content.data.end());
        auto wide = utf_utils::from_utf8(utf8);
        const auto bytes = (wide.size() + 1) * sizeof(wchar_t);
        content_written = set_global_clipboard_data(CF_UNICODETEXT, wide.c_str(), bytes);
      } catch (const std::exception &error) {
        BOOST_LOG(debug) << "Failed to convert remote clipboard text: " << error.what();
      }
    } else if (content.mime_type == LI_CLIPBOARD_MIME_PNG &&
               content.data.size() <= clipboard_max_host_bytes &&
               LiIsValidClipboardPngHeader(content.data.data(), content.data.size())) {
      content_written = set_global_clipboard_data(clipboard_png_format(), content.data.data(), content.data.size());
      if (!dibv5.empty()) {
        content_written =
          set_global_clipboard_data(CF_DIBV5, dibv5.data(), dibv5.size()) ||
          content_written;
      }
    }

    if (!content_written) {
      BOOST_LOG(warning) << "Failed to set clipboard content";
      return false;
    }

    clipboard_identity_t identity {
      clipboard_identity_magic,
      content.mime_type,
      {},
      content.origin_id,
      content.item_id,
    };
    if (!set_global_clipboard_data(clipboard_identity_format(), &identity, sizeof(identity))) {
      BOOST_LOG(debug) << "Failed to attach clipboard identity metadata";
    }
    return true;
  }

  bool getFileVersionInfo(const std::filesystem::path &file_path, std::string &version_str) {
    DWORD handle = 0;
    DWORD size = GetFileVersionInfoSizeW(file_path.wstring().c_str(), &handle);
    if (size == 0) {
      return false;
    }

    std::vector<BYTE> buffer(size);
    if (!GetFileVersionInfoW(file_path.wstring().c_str(), handle, size, buffer.data())) {
      return false;
    }

    VS_FIXEDFILEINFO *file_info = nullptr;
    if (UINT file_info_size = 0; !VerQueryValueW(buffer.data(), L"\\", (LPVOID *) &file_info, &file_info_size)) {
      return false;
    }

    DWORD major = HIWORD(file_info->dwFileVersionMS);
    DWORD minor = LOWORD(file_info->dwFileVersionMS);
    DWORD build = HIWORD(file_info->dwFileVersionLS);
    DWORD revision = LOWORD(file_info->dwFileVersionLS);

    version_str = std::format("{}.{}.{}.{}", major, minor, build, revision);

    return true;
  }

  std::string resolve_render_device() {
    return {};
  }
}  // namespace platf
