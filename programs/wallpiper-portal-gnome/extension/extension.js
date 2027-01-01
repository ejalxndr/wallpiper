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

import Wallpiper from 'gi://Wallpiper?version=1.0';
import {
    Extension,
    InjectionManager,
} from 'resource:///org/gnome/shell/extensions/extension.js';
import * as Main from 'resource:///org/gnome/shell/ui/main.js';
import * as Workspace from 'resource:///org/gnome/shell/ui/workspace.js';
import * as WorkspaceAnimation from 'resource:///org/gnome/shell/ui/workspaceAnimation.js';

export default class WallpiperExtension extends Extension {
    enable() {
        try {
            Wallpiper.portal_start(global.backend, global.window_group, global.display);
            console.log('[wallpiper-gnome] portal started');
        } catch (e) {
            console.error(`[wallpiper-gnome] portal_start() failed: ${e.message}`);
            return;
        }

        this._injectionManager = new InjectionManager();
        this._hookOverviewBackgrounds();
    }

    _hookOverviewBackgrounds() {
        this._injectionManager.overrideMethod(
            Workspace.WorkspaceBackground.prototype,
            '_init',
            originalMethod => {
                return function (...args) {
                    originalMethod.apply(this, args);

                    const monitor = Main.layoutManager.monitors[this._monitorIndex];
                    if (!monitor || !this._backgroundGroup)
                        return;

                    const mirror = Wallpiper.portal_attach_mirror(
                        this._backgroundGroup,
                        monitor.x,
                        monitor.y,
                        monitor.width,
                        monitor.height,
                        true
                    );
                    if (!mirror)
                        return;

                    this._wallpiperMirror = mirror;

                    if (this._workarea) {
                        Wallpiper.portal_mirror_set_rounded_clip_bounds(
                            mirror,
                            this._workarea.x - monitor.x,
                            this._workarea.y - monitor.y,
                            this._workarea.width,
                            this._workarea.height
                        );
                    }

                    const radius =
                        this._bgManager?.backgroundActor?.content?.rounded_clip_radius ?? 0;
                    Wallpiper.portal_mirror_set_rounded_clip_radius(mirror, radius);

                    let changedId = 0;
                    if (this._bgManager) {
                        changedId = this._bgManager.connect('changed', () => {
                            if (this._wallpiperMirror && this._backgroundGroup) {
                                this._backgroundGroup.set_child_above_sibling(
                                    this._wallpiperMirror,
                                    null
                                );
                            }
                        });
                    }

                    mirror.connect('destroy', () => {
                        if (changedId && this._bgManager) {
                            this._bgManager.disconnect(changedId);
                            changedId = 0;
                        }
                        if (this._wallpiperMirror === mirror)
                            this._wallpiperMirror = null;
                    });
                };
            }
        );

        this._injectionManager.overrideMethod(
            Workspace.WorkspaceBackground.prototype,
            '_updateBorderRadius',
            originalMethod => {
                return function (...args) {
                    originalMethod.apply(this, args);
                    if (!this._wallpiperMirror)
                        return;

                    const radius =
                        this._bgManager?.backgroundActor?.content?.rounded_clip_radius ?? 0;
                    Wallpiper.portal_mirror_set_rounded_clip_radius(
                        this._wallpiperMirror,
                        radius
                    );
                };
            }
        );

        this._injectionManager.overrideMethod(
            Workspace.WorkspaceBackground.prototype,
            '_updateRoundedClipBounds',
            originalMethod => {
                return function (...args) {
                    originalMethod.apply(this, args);
                    if (!this._wallpiperMirror || !this._workarea)
                        return;

                    const monitor = Main.layoutManager.monitors[this._monitorIndex];
                    if (!monitor)
                        return;

                    Wallpiper.portal_mirror_set_rounded_clip_bounds(
                        this._wallpiperMirror,
                        this._workarea.x - monitor.x,
                        this._workarea.y - monitor.y,
                        this._workarea.width,
                        this._workarea.height
                    );
                };
            }
        );

        this._injectionManager.overrideMethod(
            WorkspaceAnimation.WorkspaceBackground.prototype,
            '_createBackground',
            originalMethod => {
                return function (...args) {
                    originalMethod.apply(this, args);

                    const container = this._bgManager?._container;
                    const monitor = this._monitor;
                    if (!container || !monitor)
                        return;

                    Wallpiper.portal_attach_mirror(
                        container,
                        monitor.x,
                        monitor.y,
                        monitor.width,
                        monitor.height,
                        false
                    );
                };
            }
        );
    }

    disable() {
        if (this._injectionManager) {
            this._injectionManager.clear();
            this._injectionManager = null;
        }
        Wallpiper.portal_stop();
    }
}
