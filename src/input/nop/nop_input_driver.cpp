/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <cstring>

#include <rex/input/flags.h>
#include <rex/input/nop/nop_input_driver.h>
#include <rex/logging.h>

#ifdef __ANDROID__
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#endif

namespace rex::input::nop {

namespace {

// A single device, so its handle is a constant.
constexpr rex::input::DeviceId kNopDevice = static_cast<rex::input::DeviceId>(0x4E4F5000);

#ifdef __ANDROID__
// Android headless test input: the "nop" pad of user 0 takes its state from a
// loopback TCP listener (REXGLUE_VPAD_PORT, default 9192), so a PC-side route
// script can drive it through `adb forward`. One line per state:
//   "<buttons> <lt> <rt> <lx> <ly> <rx> <ry>\n"  (decimal XInput values)
// No client: the pad stays idle, exactly like the plain nop driver.
std::mutex g_vpad_lock;
uint32_t g_vpad_packet = 0;
uint16_t g_vpad_buttons = 0;
uint8_t g_vpad_lt = 0, g_vpad_rt = 0;
int16_t g_vpad_lx = 0, g_vpad_ly = 0, g_vpad_rx = 0, g_vpad_ry = 0;

void VpadApplyLine(const std::string& line) {
  int b = 0, lt = 0, rt = 0, lx = 0, ly = 0, rx = 0, ry = 0;
  if (std::sscanf(line.c_str(), "%d %d %d %d %d %d %d", &b, &lt, &rt, &lx, &ly, &rx, &ry) != 7) {
    REXLOG_WARN("Vpad: ignored line '{}'", line);
    return;
  }
  std::lock_guard<std::mutex> guard(g_vpad_lock);
  g_vpad_buttons = static_cast<uint16_t>(b);
  g_vpad_lt = static_cast<uint8_t>(lt);
  g_vpad_rt = static_cast<uint8_t>(rt);
  g_vpad_lx = static_cast<int16_t>(lx);
  g_vpad_ly = static_cast<int16_t>(ly);
  g_vpad_rx = static_cast<int16_t>(rx);
  g_vpad_ry = static_cast<int16_t>(ry);
  ++g_vpad_packet;
  REXLOG_INFO("Vpad: state #{} buttons {:04X} lt {} rt {} l ({}, {}) r ({}, {})", g_vpad_packet, b,
              lt, rt, lx, ly, rx, ry);
}

void VpadListenerRun() {
  uint16_t port = 9192;
  if (const char* env = std::getenv("REXGLUE_VPAD_PORT")) {
    const int p = std::atoi(env);
    if (p > 0 && p < 65536) {
      port = static_cast<uint16_t>(p);
    }
  }
  const int listen_sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listen_sock < 0) {
    REXLOG_WARN("Vpad listener: could not create socket");
    return;
  }
  int reuse = 1;
  ::setsockopt(listen_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(listen_sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0 ||
      ::listen(listen_sock, 4) != 0) {
    REXLOG_WARN("Vpad listener: could not bind/listen on 127.0.0.1:{}", port);
    ::close(listen_sock);
    return;
  }
  REXLOG_INFO("Vpad listener active on 127.0.0.1:{}", port);
  for (;;) {
    const int client = ::accept(listen_sock, nullptr, nullptr);
    if (client < 0) {
      continue;
    }
    REXLOG_INFO("Vpad: client connected");
    std::string pending;
    char buf[512];
    for (;;) {
      const ssize_t n = ::recv(client, buf, sizeof(buf), 0);
      if (n <= 0) {
        break;
      }
      pending.append(buf, static_cast<size_t>(n));
      size_t eol;
      while ((eol = pending.find('\n')) != std::string::npos) {
        std::string line = pending.substr(0, eol);
        pending.erase(0, eol + 1);
        if (!line.empty() && line.back() == '\r') {
          line.pop_back();
        }
        if (!line.empty()) {
          VpadApplyLine(line);
        }
      }
    }
    ::close(client);
    VpadApplyLine("0 0 0 0 0 0 0");  // release everything when the client goes away
    REXLOG_INFO("Vpad: client disconnected");
  }
}
#endif  // __ANDROID__

}  // namespace

NopInputDriver::NopInputDriver(rex::ui::Window* window, size_t window_z_order)
    : InputDriver(window, window_z_order) {
#ifdef __ANDROID__
  static std::once_flag vpad_once;
  std::call_once(vpad_once, [] { std::thread(VpadListenerRun).detach(); });
#endif
}

NopInputDriver::~NopInputDriver() = default;

X_STATUS NopInputDriver::Setup() {
  return X_STATUS_SUCCESS;
}

// Spoof a connected controller for user 0 so games don't pause
// waiting for input. Returns idle state (no buttons pressed).

void NopInputDriver::EnumerateDevices(std::vector<DeviceInfo>& out) {
  DeviceInfo info;
  info.id = kNopDevice;
  info.name = "None";
  info.synthetic = true;
  out.push_back(info);
}

X_RESULT NopInputDriver::GetDeviceCapabilities(DeviceId id, uint32_t flags,
                                               X_INPUT_CAPABILITIES* out_caps) {
  if (id != kNopDevice) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (out_caps) {
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
    out_caps->sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
    out_caps->flags = 0;
    // Report standard gamepad capabilities
    out_caps->gamepad.buttons = 0xFFFF;  // All buttons supported
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ly = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_rx = static_cast<int16_t>(0x7FFF);
    out_caps->gamepad.thumb_ry = static_cast<int16_t>(0x7FFF);
    out_caps->vibration.left_motor_speed = 0xFFFF;
    out_caps->vibration.right_motor_speed = 0xFFFF;
  }
  return X_ERROR_SUCCESS;
}

X_RESULT NopInputDriver::GetDeviceState(DeviceId id, X_INPUT_STATE* out_state) {
  if (id != kNopDevice) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  if (out_state) {
    std::memset(out_state, 0, sizeof(*out_state));
    // Return idle controller state (no buttons pressed)
#ifdef __ANDROID__
    std::lock_guard<std::mutex> guard(g_vpad_lock);
    out_state->packet_number = g_vpad_packet;
    out_state->gamepad.buttons = g_vpad_buttons;
    out_state->gamepad.left_trigger = g_vpad_lt;
    out_state->gamepad.right_trigger = g_vpad_rt;
    out_state->gamepad.thumb_lx = g_vpad_lx;
    out_state->gamepad.thumb_ly = g_vpad_ly;
    out_state->gamepad.thumb_rx = g_vpad_rx;
    out_state->gamepad.thumb_ry = g_vpad_ry;
#endif
  }
  return X_ERROR_SUCCESS;
}

X_RESULT NopInputDriver::SetDeviceVibration(DeviceId id, X_INPUT_VIBRATION* vibration) {
  if (id != kNopDevice) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  // Accept vibration but do nothing
  return X_ERROR_SUCCESS;
}

X_RESULT NopInputDriver::GetDeviceKeystroke(DeviceId id, uint32_t flags,
                                            X_INPUT_KEYSTROKE* out_keystroke) {
  if (id != kNopDevice) {
    return X_ERROR_DEVICE_NOT_CONNECTED;
  }
  // No keystrokes available
  return X_ERROR_EMPTY;
}

}  // namespace rex::input::nop
