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

#include "capture_coordinator.h"

#include "capture_item.h"
#include "capture_socket.h"
#include "ctl_listener.h"
#include "x11_output_lookup.h"

#include <QCursor>
#include <QDateTime>
#include <QDebug>
#include <QEvent>
#include <QGuiApplication>
#include <QMouseEvent>
#include <QQuickWindow>
#include <QScreen>
#include <QTimer>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <vector>

#include <unistd.h>

namespace WallpiperKde {

namespace {
constexpr int kCursorSampleIntervalMs = 8;
constexpr int kPendingBufRetryIntervalMs = 250;
constexpr int32_t kCursorNormScale = 1000000;

/* must match loader/vk-layer-hook/config.h */
constexpr uint32_t kCaptureSlotCount = 3;

/*
 * a buffered tolerance, as fractional scaling mathmatically floats,
 * we could differ by a pixel on either end.
 */
constexpr int32_t kGeometryTolerancePx = 2;

bool nearlyEqual(int64_t a, int64_t b) {
  return std::abs(a - b) <= kGeometryTolerancePx;
}

WallpiperProtocol::MonitorGeometry
predictedXWaylandRect(const WallpiperProtocol::MonitorGeometry &real,
                      double globalScale) {
  WallpiperProtocol::MonitorGeometry predicted;
  predicted.x = static_cast<int32_t>(std::lround(real.x * globalScale));
  predicted.y = static_cast<int32_t>(std::lround(real.y * globalScale));
  predicted.width =
      static_cast<uint32_t>(std::lround(real.logicalWidth * globalScale));
  predicted.height =
      static_cast<uint32_t>(std::lround(real.logicalHeight * globalScale));
  return predicted;
}

QScreen *screenForLogicalPos(const QPoint &pos,
                             const QList<QScreen *> &screens) {
  for (QScreen *screen : screens) {
    if (screen && screen->geometry().contains(pos)) {
      return screen;
    }
  }
  QScreen *nearest = nullptr;
  int64_t bestDist2 = -1;
  for (QScreen *screen : screens) {
    if (!screen) {
      continue;
    }
    QRect r = screen->geometry();
    int cx = std::clamp(pos.x(), r.x(), r.x() + std::max(0, r.width() - 1));
    int cy = std::clamp(pos.y(), r.y(), r.y() + std::max(0, r.height() - 1));
    int64_t dx = static_cast<int64_t>(pos.x()) - cx;
    int64_t dy = static_cast<int64_t>(pos.y()) - cy;
    int64_t dist2 = dx * dx + dy * dy;
    if (!nearest || dist2 < bestDist2) {
      nearest = screen;
      bestDist2 = dist2;
    }
  }
  return nearest;
}
} // namespace

CaptureCoordinator *CaptureCoordinator::instance() {
  static CaptureCoordinator *coordinator = new CaptureCoordinator();
  return coordinator;
}

CaptureCoordinator::CaptureCoordinator(QObject *parent)
    : QObject(parent), m_captureSocket(new CaptureSocket(this)),
      m_ctlListener(new CtlListener(QStringLiteral("kde"), this)),
      m_cursorTimer(new QTimer(this)), m_pendingRetryTimer(new QTimer(this)) {
  connect(m_captureSocket, &CaptureSocket::bufReceived, this,
          [this](quint32 slot, quint32 width, quint32 height, quint32 format,
                 quint32 stride, quint64 modifier, bool hasGeometry,
                 qint32 geomX, qint32 geomY, int fd, int syncFd) {
            handleBuf(slot, width, height, format, stride, modifier,
                      hasGeometry, geomX, geomY, fd, syncFd);
          });
  connect(m_captureSocket, &CaptureSocket::frameReceived, this,
          [this](quint32 slot, int syncFd) {
            uint32_t channel = slot / kCaptureSlotCount;
            m_channelLastFrameMs[channel] = QDateTime::currentMSecsSinceEpoch();
            if (WallpaperCaptureItem *item = channelItem(channel)) {
              item->stageFrame(slot, syncFd);
            } else {
              if (syncFd >= 0) {
                ::close(syncFd);
              }
              if (m_loggedDroppedChannels.insert(channel).second) {
                qWarning() << "[coordinator] dropping frames for channel"
                           << channel
                           << "- output not bound yet (further drops on this "
                              "channel won't be logged)";
              }
            }
          });
  connect(m_captureSocket, &CaptureSocket::shmReceived, this,
          [this](quint32 width, quint32 height, quint32 stride, int fd) {
            if (m_primaryItem) {
              m_primaryItem->stageShm(width, height, stride, fd);
            } else {
              ::close(fd);
            }
          });

  m_ctlListener->setCursorPosProvider(
      [this]() -> std::optional<WallpiperProtocol::CtlResponseCursorPos> {
        std::lock_guard<std::mutex> lock(m_cursorMutex);
        return m_cursorPos;
      });
  m_ctlListener->setCursorButtonsProvider(
      [this]() -> std::optional<WallpiperProtocol::CtlResponseCursorButtons> {
        return WallpiperProtocol::CtlResponseCursorButtons{
            m_mouseButtons.load(), m_leftPressSeq.load(),
            m_leftReleaseSeq.load()};
      });
  m_ctlListener->setWindowStateProvider(
      [this]() -> std::optional<WallpiperProtocol::CtlResponseWindowState> {
        std::lock_guard<std::mutex> lock(m_windowStateMutex);
        return m_windowState;
      });
  m_ctlListener->setGeometryProvider(
      [this]() -> std::optional<WallpiperProtocol::MonitorGeometry> {
        std::optional<WallpiperProtocol::MonitorGeometry> result;
        QMetaObject::invokeMethod(
            this, [this, &result]() { result = geometryFromActiveItem(); },
            Qt::BlockingQueuedConnection);
        return result;
      });
  m_ctlListener->setRenderNodeProvider(
      [this]() -> std::optional<std::pair<uint32_t, uint32_t>> {
        std::optional<std::pair<uint32_t, uint32_t>> result;
        QMetaObject::invokeMethod(
            this,
            [this, &result]() {
              if (!m_primaryItem) {
                return;
              }
              uint32_t major = 0, minor = 0;
              if (m_primaryItem->queryRenderNode(&major, &minor)) {
                result = std::make_pair(major, minor);
              }
            },
            Qt::BlockingQueuedConnection);
        return result;
      });
  m_ctlListener->setDetachHandler([this]() {
    QMetaObject::invokeMethod(
        this, [this]() { handleDetach(); }, Qt::BlockingQueuedConnection);
  });
  m_ctlListener->setDebugHandler([this](bool enabled) {
    QMetaObject::invokeMethod(
        this, [this, enabled]() { handleSetDebug(enabled); },
        Qt::BlockingQueuedConnection);
  });
  m_ctlListener->setVideoHandler(
      [this](const WallpiperProtocol::VideoMonitor *monitor,
             const QString &path, QString &err) -> bool {
        std::optional<WallpiperProtocol::VideoMonitor> target;
        if (monitor) {
          target = *monitor;
        }
        QMetaObject::invokeMethod(
            this,
            [this, target, path, &err]() {
              if (m_nativeVideoSupported == false) {
                err = QStringLiteral("unrecognized command");
              } else if (!m_nativeVideoSupported && !path.isEmpty()) {
                err = QStringLiteral("native video not ready");
              } else {
                handleNativeVideo(target ? &*target : nullptr, path);
              }
            },
            Qt::BlockingQueuedConnection);
        return err.isEmpty();
      });
  m_ctlListener->setVideoSettingsHandler(
      [this](const WallpiperProtocol::VideoSettingsRequest &request) {
        QMetaObject::invokeMethod(
            this, [this, request]() { handleNativeVideoSettings(request); },
            Qt::BlockingQueuedConnection);
      });
  m_ctlListener->setCaptureHandler(
      [this](uint32_t channel, const QString &path, QString &err) -> bool {
        return captureChannel(channel, path, err);
      });

  m_pendingRetryTimer->setInterval(kPendingBufRetryIntervalMs);
  connect(m_pendingRetryTimer, &QTimer::timeout, this,
          [this]() { retryPendingBufs(); });

  m_cursorTimer->setInterval(kCursorSampleIntervalMs);
  m_cursorTimer->setTimerType(Qt::PreciseTimer);
  connect(m_cursorTimer, &QTimer::timeout, this, [this]() { sampleCursor(); });
}

double CaptureCoordinator::screenScale(QScreen *screen,
                                       bool *fromWindow) const {
  if (fromWindow) {
    *fromWindow = false;
  }
  for (auto *item : m_items) {
    QQuickWindow *win = item->window();
    if (win && win->screen() == screen) {
      double dpr = win->devicePixelRatio();
      if (dpr > 0.0) {
        if (fromWindow) {
          *fromWindow = true;
        }
        return dpr;
      }
    }
  }
  double dpr = screen ? screen->devicePixelRatio() : 1.0;
  return dpr > 0.0 ? dpr : 1.0;
}

/*
 * X11 only has one global scale factor, which translates over to KWin's
 * XWayland policy (the maximum scale across screens). Needed to match
 * synthetic monitor dimensions.
 */
double CaptureCoordinator::xwaylandGlobalScale() const {
  double maxScale = 0.0;
  for (auto *item : m_items) {
    QQuickWindow *win = item->window();
    if (win && win->devicePixelRatio() > maxScale) {
      maxScale = win->devicePixelRatio();
    }
  }
  if (maxScale > 0.0) {
    return maxScale;
  }
  QScreen *primary = QGuiApplication::primaryScreen();
  double scale = primary ? primary->devicePixelRatio() : 1.0;
  return scale > 0.0 ? scale : 1.0;
}

void CaptureCoordinator::sampleCursor() {
  QPoint pos = QCursor::pos();
  WallpiperProtocol::CtlResponseCursorPos sample;
  sample.x = pos.x();
  sample.y = pos.y();

  const QList<QScreen *> screens = QGuiApplication::screens();
  QScreen *active = screenForLogicalPos(pos, screens);
  if (active) {
    QRect r = active->geometry();
    bool fromWindow = false;
    double scale = screenScale(active, &fromWindow);

    double u =
        r.width() > 0
            ? std::clamp((pos.x() - r.x()) / static_cast<double>(r.width()),
                         0.0, 1.0)
            : 0.0;
    double v =
        r.height() > 0
            ? std::clamp((pos.y() - r.y()) / static_cast<double>(r.height()),
                         0.0, 1.0)
            : 0.0;

    int minX = r.x();
    int minY = r.y();
    int maxX = r.x() + r.width();
    int maxY = r.y() + r.height();
    for (QScreen *s : screens) {
      if (!s) {
        continue;
      }
      QRect g = s->geometry();
      minX = std::min(minX, g.x());
      minY = std::min(minY, g.y());
      maxX = std::max(maxX, g.x() + g.width());
      maxY = std::max(maxY, g.y() + g.height());
    }
    double bw = static_cast<double>(maxX - minX);
    double bh = static_cast<double>(maxY - minY);
    double scx = bw > 0.0 ? (r.x() + r.width() * 0.5 - minX) / bw : 0.5;
    double scy = bh > 0.0 ? (r.y() + r.height() * 0.5 - minY) / bh : 0.5;

    sample.hasMonitor = true;
    sample.normX = static_cast<int32_t>(std::lround(u * kCursorNormScale));
    sample.normY = static_cast<int32_t>(std::lround(v * kCursorNormScale));
    sample.monitorCx = static_cast<int32_t>(
        std::lround(std::clamp(scx, 0.0, 1.0) * kCursorNormScale));
    sample.monitorCy = static_cast<int32_t>(
        std::lround(std::clamp(scy, 0.0, 1.0) * kCursorNormScale));
    if (fromWindow) {
      sample.physWidth = static_cast<int32_t>(std::lround(r.width() * scale));
      sample.physHeight = static_cast<int32_t>(std::lround(r.height() * scale));
    }

    /* Fallback Wine-space coordinates for older clients that only read x, y:
     * primary output at (0, 0), other outputs offset in physical pixels. */
    QScreen *primary = QGuiApplication::primaryScreen();
    if (primary) {
      const QPoint origin = r.topLeft();
      const QPoint primaryOrigin = primary->geometry().topLeft();
      double fx = (origin.x() - primaryOrigin.x()) * scale +
                  (pos.x() - origin.x()) * scale;
      double fy = (origin.y() - primaryOrigin.y()) * scale +
                  (pos.y() - origin.y()) * scale;
      sample.x = static_cast<int32_t>(std::lround(fx));
      sample.y = static_cast<int32_t>(std::lround(fy));
    }
  }

  std::lock_guard<std::mutex> lock(m_cursorMutex);
  m_cursorPos = sample;
}

CaptureCoordinator::~CaptureCoordinator() { teardownSockets(); }

void CaptureCoordinator::registerItem(WallpaperCaptureItem *item) {
  if (!item ||
      std::find(m_items.begin(), m_items.end(), item) != m_items.end()) {
    return;
  }
  m_items.push_back(item);
  /* native videos are assigned by screen position; desktop windows are also
   * filtered so left clicks on the desktop reach interactive wallpapers */
  auto watchScreen = [this](QQuickWindow *window) {
    if (window) {
      connect(window, &QWindow::screenChanged, this,
              &CaptureCoordinator::applyNativeVideos, Qt::UniqueConnection);
      if (m_watchedWindows.insert(window).second) {
        window->installEventFilter(this);
        connect(window, &QObject::destroyed, this,
                [this, window]() { m_watchedWindows.erase(window); });
      }
    }
    applyNativeVideos();
  };
  connect(item, &QQuickItem::windowChanged, this, watchScreen);
  watchScreen(item->window());
  ensureSocketsBound();
  reevaluateActiveItem();
  retryPendingBufs();
}

void CaptureCoordinator::unregisterItem(WallpaperCaptureItem *item) {
  auto it = std::find(m_items.begin(), m_items.end(), item);
  if (it == m_items.end()) {
    return;
  }
  m_items.erase(it);
  for (auto channelIt = m_channelItems.begin();
       channelIt != m_channelItems.end();) {
    if (channelIt->second == item) {
      channelIt = m_channelItems.erase(channelIt);
    } else {
      ++channelIt;
    }
  }
  if (m_primaryItem == item) {
    m_primaryItem = nullptr;
  }
  reevaluateActiveItem();
  if (m_items.empty()) {
    teardownSockets();
  }
}

bool CaptureCoordinator::eventFilter(QObject *watched, QEvent *event) {
  if (event) {
    switch (event->type()) {
    case QEvent::MouseButtonPress: {
      auto *me = static_cast<QMouseEvent *>(event);
      if (me->button() == Qt::LeftButton) {
        sampleCursor();
        m_mouseButtons.fetch_or(1u);
        m_leftPressSeq.fetch_add(1u);
      }
      break;
    }
    case QEvent::MouseButtonRelease: {
      auto *me = static_cast<QMouseEvent *>(event);
      if (me->button() == Qt::LeftButton) {
        sampleCursor();
        m_mouseButtons.fetch_and(~1u);
        m_leftReleaseSeq.fetch_add(1u);
      }
      break;
    }
    case QEvent::UngrabMouse:
      if (m_mouseButtons.fetch_and(~1u) & 1u) {
        m_leftReleaseSeq.fetch_add(1u);
      }
      break;
    default:
      break;
    }
  }
  return QObject::eventFilter(watched, event);
}

void CaptureCoordinator::updateWindowState() {
  WallpiperProtocol::CtlResponseWindowState state;
  QScreen *primary = QGuiApplication::primaryScreen();
  std::unordered_set<QScreen *> seenScreens;

  for (auto *item : m_items) {
    QQuickWindow *win = item ? item->window() : nullptr;
    QScreen *screen = win ? win->screen() : nullptr;
    if (!screen || !seenScreens.insert(screen).second) {
      continue;
    }
    auto geom = item->currentGeometry();
    if (!geom) {
      continue;
    }
    WallpiperProtocol::WindowStateMonitor mon;
    mon.x = geom->x;
    mon.y = geom->y;
    mon.physWidth = static_cast<int32_t>(geom->width);
    mon.physHeight = static_cast<int32_t>(geom->height);
    mon.isPrimary = (screen == primary);
    mon.flags = item->windowStateFlags();
    state.monitors.push_back(mon);
  }

  std::lock_guard<std::mutex> lock(m_windowStateMutex);
  m_windowState = std::move(state);
}

void CaptureCoordinator::reevaluateActiveItem() {
  WallpaperCaptureItem *candidate = nullptr;
  QScreen *primary = QGuiApplication::primaryScreen();
  for (auto *item : m_items) {
    if (item->window() && item->window()->screen() == primary) {
      candidate = item;
      break;
    }
  }
  if (!candidate && !m_items.empty()) {
    candidate = m_items.front();
  }
  applyNativeVideos();
  updateWindowState();
  if (candidate == m_primaryItem) {
    return;
  }
  m_primaryItem = candidate;
  if (m_primaryItem) {
    qInfo() << "[coordinator] primary wallpaper item is now on screen"
            << (m_primaryItem->window() && m_primaryItem->window()->screen()
                    ? m_primaryItem->window()->screen()->name()
                    : QStringLiteral("<none>"));
  }
}

WallpaperCaptureItem *CaptureCoordinator::channelItem(uint32_t channel) const {
  auto it = m_channelItems.find(channel);
  return it == m_channelItems.end() ? nullptr : it->second;
}

WallpaperCaptureItem *
CaptureCoordinator::claimItemByOutputName(uint32_t channel,
                                          const QString &name) {
  for (auto *item : m_items) {
    bool alreadyClaimed = false;
    for (const auto &[boundChannel, boundItem] : m_channelItems) {
      if (boundItem == item) {
        alreadyClaimed = true;
        break;
      }
    }
    if (alreadyClaimed) {
      continue;
    }
    QScreen *screen = item->window() ? item->window()->screen() : nullptr;
    if (screen && screen->name() == name) {
      m_channelItems[channel] = item;
      qInfo() << "[coordinator] channel" << channel
              << "matched by XRandR output name" << name;
      return item;
    }
  }
  return nullptr;
}

bool CaptureCoordinator::itemMatchesSize(
    WallpaperCaptureItem *item, quint32 width, quint32 height,
    const std::optional<QString> &x11Name) const {
  QQuickWindow *win = item ? item->window() : nullptr;
  QScreen *screen = win ? win->screen() : nullptr;
  if (x11Name && screen && screen->name() == *x11Name) {
    return true;
  }
  std::optional<WallpiperProtocol::MonitorGeometry> geometry =
      item ? item->currentGeometry() : std::nullopt;
  if (!geometry) {
    return false;
  }
  if (win && win->devicePixelRatio() > 0.0) {
    double dpr = win->devicePixelRatio();
    auto physW =
        static_cast<uint32_t>(std::lround(geometry->logicalWidth * dpr));
    auto physH =
        static_cast<uint32_t>(std::lround(geometry->logicalHeight * dpr));
    if (nearlyEqual(physW, width) && nearlyEqual(physH, height)) {
      return true;
    }
  }
  WallpiperProtocol::MonitorGeometry predicted =
      predictedXWaylandRect(*geometry, xwaylandGlobalScale());
  return nearlyEqual(predicted.width, width) &&
         nearlyEqual(predicted.height, height);
}

WallpaperCaptureItem *CaptureCoordinator::claimItemForSize(uint32_t channel,
                                                           quint32 width,
                                                           quint32 height,
                                                           bool allowTakeover) {
  std::optional<QString> x11Name = x11OutputForSize(width, height);
  if (x11Name) {
    if (WallpaperCaptureItem *item = claimItemByOutputName(channel, *x11Name)) {
      return item;
    }
  }

  double globalScale = xwaylandGlobalScale();
  for (auto *item : m_items) {
    bool alreadyClaimed = false;
    for (const auto &[boundChannel, boundItem] : m_channelItems) {
      if (boundItem == item) {
        alreadyClaimed = true;
        break;
      }
    }
    if (alreadyClaimed) {
      continue;
    }
    if (itemMatchesSize(item, width, height, x11Name)) {
      m_channelItems[channel] = item;
      QScreen *screen = item->window() ? item->window()->screen() : nullptr;
      qInfo() << "[coordinator] channel" << channel << "bound to screen"
              << (screen ? screen->name() : QStringLiteral("<unknown>"))
              << "for stream" << width << "x" << height << "(XWayland scale"
              << globalScale << ")";
      return item;
    }
  }

  /* Without X11 window geometry (e.g. PROTON_ENABLE_WAYLAND=1), switching
   * renderers (scene <-> web) can open a new wire channel while the old
   * channel still holds the screen binding. Let the new stream take over the
   * matching screen whose existing channel is oldest. */
  if (!allowTakeover) {
    return nullptr;
  }

  WallpaperCaptureItem *takeoverItem = nullptr;
  qint64 oldestFrameMs = std::numeric_limits<qint64>::max();
  for (auto *item : m_items) {
    if (!itemMatchesSize(item, width, height, x11Name)) {
      continue;
    }
    qint64 itemLastFrameMs = 0;
    bool hasOtherOwner = false;
    for (const auto &[boundChannel, boundItem] : m_channelItems) {
      if (boundItem == item && boundChannel != channel) {
        hasOtherOwner = true;
        auto it = m_channelLastFrameMs.find(boundChannel);
        if (it != m_channelLastFrameMs.end()) {
          itemLastFrameMs = std::max(itemLastFrameMs, it->second);
        }
      }
    }
    if (hasOtherOwner && (!takeoverItem || itemLastFrameMs < oldestFrameMs)) {
      takeoverItem = item;
      oldestFrameMs = itemLastFrameMs;
    }
  }

  if (!takeoverItem) {
    return nullptr;
  }

  for (auto it = m_channelItems.begin(); it != m_channelItems.end();) {
    if (it->first == channel || it->second == takeoverItem) {
      it = m_channelItems.erase(it);
    } else {
      ++it;
    }
  }
  m_channelItems[channel] = takeoverItem;

  QScreen *screen =
      takeoverItem->window() ? takeoverItem->window()->screen() : nullptr;
  qInfo() << "[coordinator] channel" << channel << "took over screen"
          << (screen ? screen->name() : QStringLiteral("<unknown>"))
          << "for stream" << width << "x" << height;
  return takeoverItem;
}

WallpaperCaptureItem *CaptureCoordinator::itemAtPosition(qint32 x,
                                                         qint32 y) const {
  if (auto name = x11OutputForPosition(x, y)) {
    for (auto *item : m_items) {
      QScreen *screen = item->window() ? item->window()->screen() : nullptr;
      if (screen && screen->name() == *name) {
        return item;
      }
    }
  }

  double globalScale = xwaylandGlobalScale();
  for (auto *item : m_items) {
    std::optional<WallpiperProtocol::MonitorGeometry> geometry =
        item->currentGeometry();
    if (!geometry) {
      continue;
    }
    WallpiperProtocol::MonitorGeometry predicted =
        predictedXWaylandRect(*geometry, globalScale);
    if (nearlyEqual(predicted.x, x) && nearlyEqual(predicted.y, y)) {
      return item;
    }
  }
  return nullptr;
}

/*
 * The newest stream at a position owns that screen. Channels are recycled
 * between renderers, and nothing tells us when a stream ends, so both this
 * channel's old screen and the screen's old channel may be stale.
 */
WallpaperCaptureItem *
CaptureCoordinator::claimItemForPosition(uint32_t channel, qint32 x, qint32 y) {
  WallpaperCaptureItem *item = itemAtPosition(x, y);
  if (!item || channelItem(channel) == item) {
    return item;
  }

  for (auto it = m_channelItems.begin(); it != m_channelItems.end();) {
    if (it->first == channel || it->second == item) {
      it = m_channelItems.erase(it);
    } else {
      ++it;
    }
  }
  m_channelItems[channel] = item;

  QScreen *screen = item->window() ? item->window()->screen() : nullptr;
  qInfo() << "[coordinator] channel" << channel << "bound to screen"
          << (screen ? screen->name() : QStringLiteral("<unknown>"))
          << "at position" << x << "," << y;
  return item;
}

WallpaperCaptureItem *
CaptureCoordinator::claimItem(uint32_t channel, quint32 width, quint32 height,
                              bool hasGeometry, qint32 geomX, qint32 geomY,
                              bool allowTakeover) {
  if (hasGeometry) {
    if (WallpaperCaptureItem *item =
            claimItemForPosition(channel, geomX, geomY)) {
      return item;
    }
  }
  if (WallpaperCaptureItem *item = channelItem(channel)) {
    if (allowTakeover && !hasGeometry) {
      std::optional<QString> x11Name = x11OutputForSize(width, height);
      if (!itemMatchesSize(item, width, height, x11Name)) {
        bool fitsOther = false;
        for (auto *other : m_items) {
          if (other != item && itemMatchesSize(other, width, height, x11Name)) {
            fitsOther = true;
            break;
          }
        }
        if (fitsOther) {
          m_channelItems.erase(channel);
          return claimItemForSize(channel, width, height, allowTakeover);
        }
      }
    }
    return item;
  }
  return claimItemForSize(channel, width, height, allowTakeover);
}

void CaptureCoordinator::handleBuf(quint32 slot, quint32 width, quint32 height,
                                   quint32 format, quint32 stride,
                                   quint64 modifier, bool hasGeometry,
                                   qint32 geomX, qint32 geomY, int fd,
                                   int syncFd) {
  uint32_t channel = slot / kCaptureSlotCount;
  if (fd >= 0) {
    auto known = m_knownBufs.find(slot);
    if (known != m_knownBufs.end()) {
      ::close(known->second.fd);
    }
    m_knownBufs[slot] =
        PendingBuf{width,       height, format, stride,    modifier,
                   hasGeometry, geomX,  geomY,  ::dup(fd), -1};
  }
  m_channelLastFrameMs[channel] = QDateTime::currentMSecsSinceEpoch();
  if (slot % kCaptureSlotCount == 0) {
    qInfo() << "[coordinator] channel" << channel << "buffers" << width << "x"
            << height
            << (hasGeometry ? QStringLiteral("at %1,%2").arg(geomX).arg(geomY)
                            : QStringLiteral("without position"));
  }
  WallpaperCaptureItem *item =
      claimItem(channel, width, height, hasGeometry, geomX, geomY);
  if (item) {
    item->stageBuf(slot, width, height, format, stride, modifier, fd, syncFd);
    return;
  }

  auto it = m_pendingBufs.find(slot);
  if (it != m_pendingBufs.end()) {
    ::close(it->second.fd);
    if (it->second.syncFd >= 0) {
      ::close(it->second.syncFd);
    }
  }
  m_pendingBufs[slot] =
      PendingBuf{width,       height, format, stride, modifier,
                 hasGeometry, geomX,  geomY,  fd,     syncFd};
  qInfo() << "[coordinator] no wallpaper item available yet for new channel"
          << channel << "(" << width << "x" << height << "), queued for retry";
}

void CaptureCoordinator::retryPendingBufs() {
  for (auto it = m_pendingBufs.begin(); it != m_pendingBufs.end();) {
    quint32 slot = it->first;
    const PendingBuf &pending = it->second;
    uint32_t channel = slot / kCaptureSlotCount;
    WallpaperCaptureItem *item =
        claimItem(channel, pending.width, pending.height, pending.hasGeometry,
                  pending.geomX, pending.geomY);
    if (!item) {
      ++it;
      continue;
    }
    item->stageBuf(slot, pending.width, pending.height, pending.format,
                   pending.stride, pending.modifier, pending.fd,
                   pending.syncFd);
    it = m_pendingBufs.erase(it);
  }
  restoreChannelsFromKnownBufs();
}

bool CaptureCoordinator::positionTaken(const PendingBuf &buf) const {
  if (!buf.hasGeometry) {
    return false;
  }
  WallpaperCaptureItem *item = itemAtPosition(buf.geomX, buf.geomY);
  if (!item) {
    return false;
  }
  return std::any_of(
      m_knownBufs.begin(), m_knownBufs.end(), [&](const auto &entry) {
        const PendingBuf &other = entry.second;
        return channelItem(entry.first / kCaptureSlotCount) == item &&
               other.hasGeometry && other.geomX == buf.geomX &&
               other.geomY == buf.geomY;
      });
}

void CaptureCoordinator::restoreChannelsFromKnownBufs() {
  constexpr qint64 kLiveChannelMs = 2000;
  qint64 now = QDateTime::currentMSecsSinceEpoch();
  std::unordered_set<uint32_t> tried;
  for (const auto &[slot, known] : m_knownBufs) {
    uint32_t channel = slot / kCaptureSlotCount;
    if (channelItem(channel) || !tried.insert(channel).second) {
      continue;
    }
    auto lastFrame = m_channelLastFrameMs.find(channel);
    if (lastFrame == m_channelLastFrameMs.end() ||
        now - lastFrame->second > kLiveChannelMs) {
      continue;
    }
    bool pending = false;
    for (const auto &[pendingSlot, unused] : m_pendingBufs) {
      pending = pending || pendingSlot / kCaptureSlotCount == channel;
    }
    if (pending || positionTaken(known)) {
      continue;
    }
    WallpaperCaptureItem *item =
        claimItem(channel, known.width, known.height, known.hasGeometry,
                  known.geomX, known.geomY, /*allowTakeover=*/false);
    if (!item) {
      continue;
    }
    qInfo() << "[coordinator] channel" << channel
            << "rebound from its known buffers";
    for (const auto &[otherSlot, buf] : m_knownBufs) {
      if (otherSlot / kCaptureSlotCount != channel) {
        continue;
      }
      int fd = ::dup(buf.fd);
      if (fd >= 0) {
        item->stageBuf(otherSlot, buf.width, buf.height, buf.format, buf.stride,
                       buf.modifier, fd, -1);
      }
    }
    m_loggedDroppedChannels.erase(channel);
  }
}

void CaptureCoordinator::forgetKnownBufs() {
  for (auto &[slot, known] : m_knownBufs) {
    if (known.fd >= 0) {
      ::close(known.fd);
    }
  }
  m_knownBufs.clear();
  m_channelLastFrameMs.clear();
}

void CaptureCoordinator::ensureSocketsBound() {
  m_captureSocket->start();
  m_ctlListener->start();
  if (!m_cursorTimer->isActive()) {
    m_cursorTimer->start();
  }
  if (!m_pendingRetryTimer->isActive()) {
    m_pendingRetryTimer->start();
  }
}

void CaptureCoordinator::teardownSockets() {
  m_captureSocket->stop();
  m_ctlListener->stop();
  m_cursorTimer->stop();
  m_pendingRetryTimer->stop();
  clearPendingBufs();
}

void CaptureCoordinator::clearPendingBufs() {
  for (auto &[slot, pending] : m_pendingBufs) {
    ::close(pending.fd);
    if (pending.syncFd >= 0) {
      ::close(pending.syncFd);
    }
  }
  m_pendingBufs.clear();
  m_loggedDroppedChannels.clear();
  /* the capture layer announces its buffers again on the next socket */
  forgetKnownBufs();
}

std::optional<WallpiperProtocol::MonitorGeometry>
CaptureCoordinator::geometryFromActiveItem() const {
  if (!m_primaryItem) {
    return std::nullopt;
  }
  return m_primaryItem->currentGeometry();
}

void CaptureCoordinator::handleDetach() {
  /* the daemon is going away; native playback must not outlive it */
  handleNativeVideo(nullptr, QString());
  for (auto *item : m_items) {
    item->requestDetach();
  }
  /* the next Wallpaper Engine session may number its channels differently */
  m_channelItems.clear();
  clearPendingBufs();
  forgetKnownBufs();
  m_loggedDroppedChannels.clear();
  qInfo() << "[ctl] detached, released all buffers";
}

void CaptureCoordinator::setNativeVideoSupported(bool supported) {
  if (m_nativeVideoSupported == supported) {
    return;
  }
  m_nativeVideoSupported = supported;
  if (!supported) {
    qWarning() << "[coordinator] can't load the native video player, is Qt "
                  "Multimedia installed? Wallpaper Engine will play videos";
  }
}

void CaptureCoordinator::handleNativeVideo(
    const WallpiperProtocol::VideoMonitor *monitor, const QString &path) {
  if (!monitor) {
    if (path.isEmpty()) {
      m_nativeVideos.clear();
    }
  } else if (path.isEmpty()) {
    m_nativeVideos.erase(monitor->index);
  } else {
    NativeVideo &video = m_nativeVideos[monitor->index];
    video.monitor = *monitor;
    video.url = QUrl::fromLocalFile(path);
  }
  qInfo() << "[ctl] native video ->"
          << (monitor ? QStringLiteral("monitor %1").arg(monitor->index)
                      : QStringLiteral("all monitors"))
          << (path.isEmpty() ? QStringLiteral("off") : path);
  applyNativeVideos();
}

void CaptureCoordinator::handleNativeVideoSettings(
    const WallpiperProtocol::VideoSettingsRequest &request) {
  auto it = m_nativeVideos.find(request.monitor.index);
  if (it == m_nativeVideos.end()) {
    return;
  }
  it->second.settings = request.settings;
  qInfo() << "[ctl] native video settings: monitor" << request.monitor.index
          << "volume" << request.settings.volume << "fullscreen"
          << request.settings.fullscreen << "maximized"
          << request.settings.maximized << "focus" << request.settings.focus;
  applyNativeVideos();
}

/* Gives each screen the native video of the Wallpaper Engine monitor that
 * corresponds to it: the one in the same cell of the monitor grid, where
 * screens are ranked by position. A lone screen shows the lowest-numbered
 * monitor's. Each distinct video plays its audio from one screen only. */
void CaptureCoordinator::applyNativeVideos() {
  std::vector<int> xs, ys;
  for (auto *item : m_items) {
    QScreen *screen = item->window() ? item->window()->screen() : nullptr;
    if (screen) {
      xs.push_back(screen->geometry().x());
      ys.push_back(screen->geometry().y());
    }
  }
  auto rankOf = [](std::vector<int> values, int value) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return static_cast<int>(
        std::lower_bound(values.begin(), values.end(), value) - values.begin());
  };

  std::vector<QUrl> audible;
  /* primary screen first, so it keeps the audio when screens share a video */
  std::vector<WallpaperCaptureItem *> ordered;
  if (m_primaryItem) {
    ordered.push_back(m_primaryItem);
  }
  for (auto *item : m_items) {
    if (item != m_primaryItem) {
      ordered.push_back(item);
    }
  }
  for (auto *item : ordered) {
    const NativeVideo *video = nullptr;
    if (m_items.size() == 1) {
      if (!m_nativeVideos.empty()) {
        video = &m_nativeVideos.begin()->second;
      }
    } else if (QScreen *screen =
                   item->window() ? item->window()->screen() : nullptr) {
      int col = rankOf(xs, screen->geometry().x());
      int row = rankOf(ys, screen->geometry().y());
      for (const auto &[index, candidate] : m_nativeVideos) {
        if (candidate.monitor.col == col && candidate.monitor.row == row) {
          video = &candidate;
          break;
        }
      }
    }
    QUrl url = video ? video->url : QUrl();
    if (url != item->nativeVideo()) {
      QScreen *screen = item->window() ? item->window()->screen() : nullptr;
      qInfo() << "[coordinator] screen"
              << (screen ? screen->name() : QStringLiteral("<none>"))
              << "native video ->"
              << (video ? QStringLiteral("monitor %1: %2")
                              .arg(video->monitor.index)
                              .arg(url.toLocalFile())
                        : QStringLiteral("off"));
    }
    item->setNativeVideo(url);
    item->setNativeVideoSettings(video ? video->settings
                                       : WallpiperProtocol::VideoSettings{});
    bool owner = video && std::find(audible.begin(), audible.end(),
                                    video->url) == audible.end();
    if (owner) {
      audible.push_back(video->url);
    }
    item->setNativeAudioOwner(owner);
  }
}

bool CaptureCoordinator::captureChannel(uint32_t channel, const QString &path,
                                        QString &err) {
  struct BeginCaptureResult {
    std::mutex mutex;
    std::condition_variable cv;
    bool done = false;
    std::shared_ptr<CaptureCompletion> completion;
  };
  auto begin = std::make_shared<BeginCaptureResult>();

  QMetaObject::invokeMethod(
      this,
      [this, channel, path, begin]() {
        std::shared_ptr<CaptureCompletion> completion;
        if (WallpaperCaptureItem *item = channelItem(channel)) {
          completion = item->beginCapture(path);
        }
        std::lock_guard<std::mutex> lock(begin->mutex);
        begin->completion = std::move(completion);
        begin->done = true;
        begin->cv.notify_all();
      },
      Qt::QueuedConnection);

  std::shared_ptr<CaptureCompletion> completion;
  {
    std::unique_lock<std::mutex> lock(begin->mutex);
    if (!begin->cv.wait_for(lock, std::chrono::seconds(8),
                            [&] { return begin->done; })) {
      err = QStringLiteral("timed out waiting for capture to start");
      return false;
    }
    completion = begin->completion;
  }

  if (!completion) {
    err = QStringLiteral("no wallpaper item bound to channel %1").arg(channel);
    return false;
  }

  std::unique_lock<std::mutex> lock(completion->mutex);
  bool signaled = completion->cv.wait_for(lock, std::chrono::seconds(8),
                                          [&] { return completion->done; });
  if (!signaled) {
    err = QStringLiteral("timed out waiting for capture");
    return false;
  }
  err = completion->err;
  return completion->ok;
}

void CaptureCoordinator::handleSetDebug(bool enabled) {
  for (auto *item : m_items) {
    item->setDebugEnabled(enabled);
  }
  qInfo() << "[ctl] debug overlay ->" << enabled;
}

} // namespace WallpiperKde
