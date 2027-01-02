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
import org.kde.taskmanager as TaskManager

Item {
    id: root

    required property var captureItem
    required property var wallpaper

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
        onDataChanged: stateTimer.restart()
        onCountChanged: stateTimer.restart()
        onModelReset: stateTimer.restart()
    }

    Timer {
        id: stateTimer
        interval: 80
        onTriggered: root.updateState()
    }

    function isWallpaperEngineWindow(idx) {
        const fields = [
            tasksModel.data(idx, TaskManager.AbstractTasksModel.AppId),
            tasksModel.data(idx, TaskManager.AbstractTasksModel.AppName),
            tasksModel.data(idx, TaskManager.AbstractTasksModel.LauncherUrlWithoutIcon)
        ]
        for (let f = 0; f < fields.length; f++) {
            const val = fields[f] ? String(fields[f]).toLowerCase() : ""
            if (val.indexOf("wallpaperui") >= 0
                    || val.indexOf("wallpaper64") >= 0
                    || val.indexOf("wallpaper32") >= 0
                    || val.indexOf("webwallpaper") >= 0
                    || val.indexOf("steam_app_431960") >= 0)
                return true
        }
        return false
    }

    function updateState() {
        let anyFullscreen = false
        let anyMaximized = false
        let anyFocused = false
        for (let i = 0; i < tasksModel.count; i++) {
            const idx = tasksModel.makeModelIndex(i)
            if (!tasksModel.data(idx, TaskManager.AbstractTasksModel.IsWindow)
                    || tasksModel.data(idx, TaskManager.AbstractTasksModel.IsMinimized))
                continue
            if (isWallpaperEngineWindow(idx))
                continue
            if (tasksModel.data(idx, TaskManager.AbstractTasksModel.IsFullScreen))
                anyFullscreen = true
            if (tasksModel.data(idx, TaskManager.AbstractTasksModel.IsMaximized))
                anyMaximized = true
            if (tasksModel.data(idx, TaskManager.AbstractTasksModel.IsActive))
                anyFocused = true
        }
        root.captureItem.setWindowState(anyFocused, anyMaximized, anyFullscreen)
    }

    Component.onCompleted: updateState()
}
