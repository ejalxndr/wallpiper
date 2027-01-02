/*
 * SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Ethan Alexander
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

#pragma once

#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace WallpiperProtocol {

constexpr const char *kCaptureSocketPath = "/tmp/wallpiper-capture.sock";

QString ctlSocketPath(const QString &portalName);

struct MonitorGeometry {
  int32_t x = 0;
  int32_t y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t logicalWidth = 0;
  uint32_t logicalHeight = 0;
  double scale = 1.0;

  bool operator==(const MonitorGeometry &other) const;
  bool operator!=(const MonitorGeometry &other) const;
};

QJsonObject toJson(const MonitorGeometry &geometry);
std::optional<MonitorGeometry> geometryFromJson(const QJsonObject &object);

struct BufEvent {
  uint32_t slot = 0;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t format = 0;
  uint32_t stride = 0;
  uint64_t modifier = 0;
  bool hasGeometry = false;
  int32_t geomX = 0;
  int32_t geomY = 0;
  int fd = -1;
  int syncFd = -1;
};

struct FrameEvent {
  uint32_t slot = 0;
  int syncFd = -1;
};

struct ShmEvent {
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t stride = 0;
  int fd = -1;
};

using SocketEvent = std::variant<BufEvent, FrameEvent, ShmEvent>;

std::optional<SocketEvent> parseEvent(const std::string &header,
                                      const std::vector<int> &fds);

struct RecvResult {
  std::string header;
  std::vector<int> fds;
};

std::optional<RecvResult> recvMsg(int sockFd);

int bindUnixDgram(const std::string &path);

int bindUnixStreamListener(const std::string &path, int backlog = 8);

enum class CtlRequest {
  Geometry,
  Detach,
  DebugOn,
  DebugOff,
  CursorPos,
  CursorButtons,
  WindowState,
  Ping,
  Capture,
  RenderNode,
  Video,
  VideoOff,
  VideoSettings,
};

std::optional<CtlRequest> parseCtlRequest(const std::string &line);
std::string encodeCtlRequest(CtlRequest request);

/* One of Wallpaper Engine's monitors: its index ("MonitorN") and its cell in
 * Wallpaper Engine's monitor grid (column/row from left/top). */
struct VideoMonitor {
  int index = 0;
  int col = 0;
  int row = 0;
};

/* "VIDEO <index> <col> <row> <path>": play a video natively on a monitor */
struct VideoRequest {
  VideoMonitor monitor;
  QString path;
};
/* Only valid to call when parseCtlRequest() returned CtlRequest::Video */
std::optional<VideoRequest> parseCtlRequestVideo(const std::string &line);

/* "VIDEO_OFF <index> <col> <row>", or "VIDEO_OFF" for every monitor */
struct VideoOffRequest {
  bool all = true;
  VideoMonitor monitor;
};
/* Only valid to call when parseCtlRequest() returned CtlRequest::VideoOff */
std::optional<VideoOffRequest> parseCtlRequestVideoOff(const std::string &line);

/* How a monitor's native video follows Wallpaper Engine's settings. Rules are
 * Wallpaper Engine's playback values: "run", "pause", "stop" or "mute". */
struct VideoSettings {
  int volume = 0; /* 0-100 */
  QString fullscreen = QStringLiteral("run");
  QString maximized = QStringLiteral("run");
  QString focus = QStringLiteral("run");
};

/* "VIDEO_SETTINGS <index> <col> <row> volume=.. fullscreen=.. maximized=..
 * focus=.." */
struct VideoSettingsRequest {
  VideoMonitor monitor;
  VideoSettings settings;
};
/* Only valid to call when parseCtlRequest() returned
 * CtlRequest::VideoSettings */
std::optional<VideoSettingsRequest>
parseCtlRequestVideoSettings(const std::string &line);

struct CtlRequestCapture {
  uint32_t channel = 0;
  QString path;
};
/* Only valid to call when parseCtlRequest() returned CtlRequest::Capture
 * for the same line. */
std::optional<CtlRequestCapture>
parseCtlRequestCapture(const std::string &line);

struct CtlResponseOk {};
struct CtlResponseErr {
  std::string message;
};
struct CtlResponseGeometry {
  MonitorGeometry geometry;
};
struct CtlResponseCursorPos {
  int32_t x = 0;
  int32_t y = 0;
  bool hasMonitor = false;
  int32_t normX = 0;     /* 0..1000000 within the active screen */
  int32_t normY = 0;     /* 0..1000000 within the active screen */
  int32_t monitorCx = 0; /* 0..1000000 active screen center X in desktop bbox */
  int32_t monitorCy = 0; /* 0..1000000 active screen center Y in desktop bbox */
  int32_t physWidth = 0; /* active screen physical pixel width (0 if unknown) */
  int32_t physHeight =
      0; /* active screen physical pixel height (0 if unknown) */
};
struct CtlResponseCursorButtons {
  uint32_t buttons = 0;
  uint32_t leftPressSeq = 0;
  uint32_t leftReleaseSeq = 0;
};
struct WindowStateMonitor {
  int32_t x = 0;
  int32_t y = 0;
  int32_t physWidth = 0;
  int32_t physHeight = 0;
  bool isPrimary = false;
  uint32_t flags = 0;
};
struct CtlResponseWindowState {
  std::vector<WindowStateMonitor> monitors;
};
struct CtlResponseRenderNode {
  uint32_t major = 0;
  uint32_t minor = 0;
};

using CtlResponse =
    std::variant<CtlResponseOk, CtlResponseErr, CtlResponseGeometry,
                 CtlResponseCursorPos, CtlResponseCursorButtons,
                 CtlResponseWindowState, CtlResponseRenderNode>;
std::string encodeCtlResponse(const CtlResponse &response);
} // namespace WallpiperProtocol
