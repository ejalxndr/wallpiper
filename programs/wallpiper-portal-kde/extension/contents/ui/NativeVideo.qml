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

import QtQuick
import QtMultimedia
import org.kde.taskmanager as TaskManager

Item {
    id: root

    required property var captureItem
    required property var wallpaper

    // Video wallpapers are played here (GPU-decoded) instead of through
    // Wallpaper Engine under Wine, which can't keep up with 4K video.
    // wallpiperd sets captureItem.nativeVideo while one is active, along with
    // Wallpaper Engine's volume and playback rules for it.
    MediaPlayer {
        id: nativePlayer
        source: root.captureItem.nativeVideo
        loops: MediaPlayer.Infinite
        videoOutput: nativeVideoOutput
        // Only attach audio when it's audible, and on one screen only (every
        // screen plays the video). Playback syncs to the audio clock, so a
        // sink that can't be opened would otherwise stall a silent video.
        audioOutput: root.captureItem.nativeAudioOwner && root.captureItem.nativeVolume > 0
                     ? nativeAudio : null
        onSourceChanged: windowState.apply()
        onErrorOccurred: (error, errorString) => console.warn("wallpiper: native video:", errorString)
    }

    AudioOutput {
        id: nativeAudio
        volume: root.captureItem.nativeVolume
        muted: windowState.mute
    }

    VideoOutput {
        id: nativeVideoOutput
        anchors.fill: parent
        fillMode: VideoOutput.PreserveAspectCrop
        // keep showing the captured frame until the first video frame is ready
        visible: root.captureItem.nativeVideo.toString() !== ""
                 && nativePlayer.playbackState !== MediaPlayer.StoppedState
                 && (nativePlayer.mediaStatus === MediaPlayer.BufferedMedia
                     || nativePlayer.mediaStatus === MediaPlayer.LoadedMedia)
    }

    // Wallpaper Engine's playback rules ("run", "pause", "stop" or "mute"
    // while a window on this screen is fullscreen, maximized or focused),
    // applied to the native video.
    TaskManager.VirtualDesktopInfo { id: virtualDesktopInfo }
    TaskManager.ActivityInfo { id: activityInfo }

    TaskManager.TasksModel {
        id: tasksModel
        groupMode: TaskManager.TasksModel.GroupDisabled
        screenGeometry: root.wallpaper.parent ? root.wallpaper.parent.screenGeometry : Qt.rect(0, 0, 0, 0)
        virtualDesktop: virtualDesktopInfo.currentDesktop
        activity: activityInfo.currentActivity
        filterByScreen: true
        filterByVirtualDesktop: true
        filterByActivity: true
        filterMinimized: true
        onDataChanged: windowStateTimer.restart()
        onCountChanged: windowStateTimer.restart()
    }

    Timer {
        id: windowStateTimer
        interval: 100
        onTriggered: windowState.update()
    }

    QtObject {
        id: windowState

        property bool fullscreen: false
        property bool maximized: false
        property bool focused: false

        readonly property var triggered: [
            fullscreen ? root.captureItem.fullscreenRule : "run",
            maximized ? root.captureItem.maximizedRule : "run",
            focused ? root.captureItem.focusRule : "run"
        ]
        readonly property bool pause: triggered.indexOf("pause") >= 0
                                      || triggered.indexOf("stop") >= 0
        readonly property bool mute: triggered.indexOf("mute") >= 0

        onPauseChanged: apply()

        function update() {
            let anyFullscreen = false, anyMaximized = false, anyFocused = false
            for (let i = 0; i < tasksModel.count; i++) {
                const idx = tasksModel.makeModelIndex(i)
                if (!tasksModel.data(idx, TaskManager.AbstractTasksModel.IsWindow)
                        || tasksModel.data(idx, TaskManager.AbstractTasksModel.IsMinimized))
                    continue
                if (tasksModel.data(idx, TaskManager.AbstractTasksModel.IsFullScreen))
                    anyFullscreen = true
                if (tasksModel.data(idx, TaskManager.AbstractTasksModel.IsMaximized))
                    anyMaximized = true
                if (tasksModel.data(idx, TaskManager.AbstractTasksModel.IsActive))
                    anyFocused = true
            }
            fullscreen = anyFullscreen
            maximized = anyMaximized
            focused = anyFocused
        }

        function apply() {
            if (nativePlayer.source.toString() === "")
                nativePlayer.stop()
            else if (pause)
                nativePlayer.pause()
            else
                nativePlayer.play()
        }

        Component.onCompleted: {
            update()
            apply()
        }
    }
}
