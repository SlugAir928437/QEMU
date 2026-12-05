/*
 * QEMU SDL display driver
 *
 * Copyright (c) 2003 Fabrice Bellard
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
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
/* Ported SDL 1.2 code to 2.0 by Dave Airlie. */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/cutils.h"
#include "qemu/error-report.h"
#include "ui/console.h"
#include "ui/input.h"
#include "ui/sdl2.h"
#include "system/runstate.h"
#include "system/runstate-action.h"
#include "system/system.h"
#include "qemu/log.h"
#include "qemu-main.h"

#ifdef CONFIG_X11
#include <X11/Xlib.h>
#endif

static int sdl2_num_outputs;
static struct sdl2_console *sdl2_console;

#ifdef __ANDROID__
/*
 * Limbo: Android 的 SDL 视频后端只允许一个窗口（SDL_androidwindow.c：
 * "Android only supports one window"）。ramfb + virtio-gpu 这类多显卡配置
 * 会产生多个图形控制台，但给每块显卡各建一个窗口是不可能的，因此这里只给
 * sdl2_active_idx 这一块显卡注册显示监听器（唯一窗口），运行期由
 * sdl2_switch_console() 把同一个窗口重新绑定到另一块显卡的控制台上。
 */
static int sdl2_active_idx = -1;
#endif

static SDL_Surface *guest_sprite_surface;
static int gui_grab; /* if true, all keyboard/mouse events are grabbed */
static bool alt_grab;
static bool ctrl_grab;

static int gui_saved_grab;
static int gui_fullscreen;
static int gui_grab_code = KMOD_LALT | KMOD_LCTRL;
static SDL_Cursor *sdl_cursor_normal;
static SDL_Cursor *sdl_cursor_hidden;
static int absolute_enabled;
static bool guest_cursor;
static int guest_x, guest_y;
static SDL_Cursor *guest_sprite;
static Notifier mouse_mode_notifier;

/*
 * Multi-touch state (one slot per finger).  SDL is the only backend besides
 * GTK that can deliver real touch events, so keep the per-slot state here and
 * feed it to console_handle_touch_event() just like ui/gtk.c does.
 */
static struct touch_slot touch_slots[INPUT_EVENT_SLOTS_MAX];

#define SDL2_REFRESH_INTERVAL_BUSY 10
#define SDL2_MAX_IDLE_COUNT (2 * GUI_REFRESH_INTERVAL_DEFAULT \
                             / SDL2_REFRESH_INTERVAL_BUSY + 1)

#ifdef __LIMBO__
/*
 * Limbo：SDL 显示后端的缩放模式，由 Java 侧经
 * set_qemu_var("limbo_sdl_scale_mode") 下发（jni/limbo/vm-executor-jni.c）。
 * 取值与 GTK 后端的 limbo_gtk_scale_mode 保持一致：
 *   0 = 拉伸至全屏（忽略客户机宽高比，铺满窗口）
 *   1 = 等比缩放（保持客户机宽高比，居中留边，默认）
 *   2 = 1:1（按客户机原始分辨率居中显示，超出部分裁剪）
 *  -1 = 尚未下发，按 1（等比缩放）处理。
 * 必须保持为 dlsym 可见的非 static 符号，供 sdl2-2d.c / sdl2-gl.c 读取；
 * 显式标 default visibility，保证它一定进 .dynsym（Java 侧用 dlsym 找它）。
 */
__attribute__((visibility("default")))
int limbo_sdl_scale_mode = -1;
#endif

#ifdef __LIMBO__
/*
 * Limbo：SDL 显示后端的可变刷新率（VRR）。
 * 由 Java 侧经 set_qemu_var("limbo_sdl_refresh_rate") 下发，单位为 Hz：
 *   0  = 关闭，沿用 QEMU 原有的忙(10ms)/闲(30ms)节奏；
 *   >0 = 目标刷新率（Hz，如 120），输出节奏与 Android 面板的
 *        Surface.setFrameRate() 保持一致。
 * 必须保持为 dlsym 可见的非 static 符号：Java 侧用 dlsym 找它。
 */
__attribute__((visibility("default")))
int limbo_sdl_refresh_rate = 0;

/*
 * 把 VRR 目标频率换算成 dcl->update_interval（单位 ms，与
 * GUI_REFRESH_INTERVAL_DEFAULT 一致）。
 *
 * 用户一旦显式选定了目标频率，输出节奏就必须严格按它来：QEMU 的
 * gui_update() 取所有 display listener 里最小的 update_interval 作为
 * 下一帧的间隔，所以这里只要有一次返回 30ms（原「空闲」节奏），
 * 控制台定时器就被压到 33Hz —— 面板再高也只能画出约 30~40 fps，
 * 这正是「选了高刷却固定在 40Hz」的原因。因此显式频率下不再做空闲
 * 降频；只有关闭（<= 0）时才回落到 QEMU 原有的忙/闲常量。
 */
static int limbo_sdl_refresh_interval(bool idle)
{
    int interval;

    if (limbo_sdl_refresh_rate <= 0) {
        return idle ? GUI_REFRESH_INTERVAL_DEFAULT
                     : SDL2_REFRESH_INTERVAL_BUSY;
    }
    interval = 1000 / limbo_sdl_refresh_rate;
    if (interval < 1) {
        interval = 1;
    }
    return interval;
}
#endif

/* introduced in SDL 2.0.10 */
#ifndef SDL_HINT_RENDER_BATCHING
#define SDL_HINT_RENDER_BATCHING "SDL_RENDER_BATCHING"
#endif

static void sdl_update_caption(struct sdl2_console *scon);

static struct sdl2_console *get_scon_from_window(uint32_t window_id)
{
    int i;
    for (i = 0; i < sdl2_num_outputs; i++) {
        if (sdl2_console[i].real_window == SDL_GetWindowFromID(window_id)) {
            return &sdl2_console[i];
        }
    }
    return NULL;
}

void sdl2_window_create(struct sdl2_console *scon)
{
    int flags = 0;

    if (!scon->surface) {
        return;
    }
    assert(!scon->real_window);

    if (gui_fullscreen) {
        flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    } else {
        flags |= SDL_WINDOW_RESIZABLE;
    }
    if (scon->hidden) {
        flags |= SDL_WINDOW_HIDDEN;
    }
#ifdef CONFIG_OPENGL
    if (scon->opengl) {
        flags |= SDL_WINDOW_OPENGL;
    }
#endif

    scon->real_window = SDL_CreateWindow("", SDL_WINDOWPOS_UNDEFINED,
                                         SDL_WINDOWPOS_UNDEFINED,
                                         surface_width(scon->surface),
                                         surface_height(scon->surface),
                                         flags);
    if (!scon->real_window) {
        /* e.g. Android 已经有窗口了：不要继续用 NULL 窗口建渲染器/GL 上下文 */
        error_report("SDL: window creation failed: %s", SDL_GetError());
        return;
    }
    if (scon->opengl) {
        const char *driver = "opengl";

        if (scon->opts->gl == DISPLAY_GL_MODE_ES) {
            driver = "opengles2";
        }

        SDL_SetHint(SDL_HINT_RENDER_DRIVER, driver);
        SDL_SetHint(SDL_HINT_RENDER_BATCHING, "1");

        scon->winctx = SDL_GL_CreateContext(scon->real_window);
        SDL_GL_SetSwapInterval(0);
    } else {
        /* The SDL renderer is only used by sdl2-2D, when OpenGL is disabled */
        scon->real_renderer = SDL_CreateRenderer(scon->real_window, -1, 0);
    }

#ifdef CONFIG_OPENGL
    qemu_egl_display = eglGetCurrentDisplay();
#endif

    sdl_update_caption(scon);
}

void sdl2_window_destroy(struct sdl2_console *scon)
{
    if (!scon->real_window) {
        return;
    }

    if (scon->winctx) {
        SDL_GL_DeleteContext(scon->winctx);
        scon->winctx = NULL;
    }
    if (scon->real_renderer) {
        SDL_DestroyRenderer(scon->real_renderer);
        scon->real_renderer = NULL;
    }
    SDL_DestroyWindow(scon->real_window);
    scon->real_window = NULL;
}

void sdl2_window_resize(struct sdl2_console *scon)
{
    if (!scon->real_window) {
        return;
    }

#if defined(__LIMBO__) && defined(__ANDROID__)
    /*
     * Limbo/Android：SDL 窗口的大小由 Java 侧 SurfaceView 决定
     * （surfaceChanged -> onNativeResize -> Android_SetScreenResolution）。
     * SDL 的 Android 后端没有 SetWindowSize 实现，但 SDL_SetWindowSize()
     * 会先把 window->w/h 改成这里传入的客户机分辨率，真实 EGL/ANativeWindow
     * 尺寸却不变。于是 SDL_GetWindowSize() 报的是客户机分辨率，2D 渲染路径
     * 用的却是 renderer output（真实表面）尺寸，渲染矩形与输入映射矩形就
     * 差出一个随位置线性增长的偏移。这里直接跳过，保持
     * window->w/h == 真实表面尺寸。
     */
    return;
#else
    SDL_SetWindowSize(scon->real_window,
                      surface_width(scon->surface),
                      surface_height(scon->surface));
#endif
}

static void sdl2_redraw(struct sdl2_console *scon)
{
    if (scon->opengl) {
#ifdef CONFIG_OPENGL
        sdl2_gl_redraw(scon);
#endif
    } else {
        sdl2_2d_redraw(scon);
    }
}

static void sdl_update_caption(struct sdl2_console *scon)
{
    char win_title[1024];
    char icon_title[1024];
    const char *status = "";

    if (!runstate_is_running()) {
        status = " [Stopped]";
    } else if (gui_grab) {
        if (alt_grab) {
#ifdef CONFIG_DARWIN
            status = " - Press ⌃⌥⇧G to exit grab";
#else
            status = " - Press Ctrl-Alt-Shift-G to exit grab";
#endif
        } else if (ctrl_grab) {
            status = " - Press Right-Ctrl-G to exit grab";
        } else {
#ifdef CONFIG_DARWIN
            status = " - Press ⌃⌥G to exit grab";
#else
            status = " - Press Ctrl-Alt-G to exit grab";
#endif
        }
    }

    if (qemu_name) {
        snprintf(win_title, sizeof(win_title), "QEMU (%s-%d)%s", qemu_name,
                 scon->idx, status);
        snprintf(icon_title, sizeof(icon_title), "QEMU (%s)", qemu_name);
    } else {
        snprintf(win_title, sizeof(win_title), "QEMU%s", status);
        snprintf(icon_title, sizeof(icon_title), "QEMU");
    }

    if (scon->real_window) {
        SDL_SetWindowTitle(scon->real_window, win_title);
    }
}

static void sdl_hide_cursor(struct sdl2_console *scon)
{
    if (scon->opts->has_show_cursor && scon->opts->show_cursor) {
        return;
    }

    SDL_ShowCursor(SDL_DISABLE);
    SDL_SetCursor(sdl_cursor_hidden);

    if (!qemu_input_is_absolute(scon->dcl.con)) {
        SDL_SetRelativeMouseMode(SDL_TRUE);
    }
}

static void sdl_show_cursor(struct sdl2_console *scon)
{
    if (scon->opts->has_show_cursor && scon->opts->show_cursor) {
        return;
    }

    if (!qemu_input_is_absolute(scon->dcl.con)) {
        SDL_SetRelativeMouseMode(SDL_FALSE);
    }

    if (guest_cursor &&
        (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled)) {
        SDL_SetCursor(guest_sprite);
    } else {
        SDL_SetCursor(sdl_cursor_normal);
    }

    SDL_ShowCursor(SDL_ENABLE);
}

static void sdl_grab_start(struct sdl2_console *scon)
{
    QemuConsole *con = scon ? scon->dcl.con : NULL;

    if (!con || !qemu_console_is_graphic(con)) {
        return;
    }
    /*
     * If the application is not active, do not try to enter grab state. This
     * prevents 'SDL_WM_GrabInput(SDL_GRAB_ON)' from blocking all the
     * application (SDL bug).
     */
    if (!(SDL_GetWindowFlags(scon->real_window) & SDL_WINDOW_INPUT_FOCUS)) {
        return;
    }
    if (guest_cursor) {
        SDL_SetCursor(guest_sprite);
        if (!qemu_input_is_absolute(scon->dcl.con) && !absolute_enabled) {
            SDL_WarpMouseInWindow(scon->real_window, guest_x, guest_y);
        }
    } else {
        sdl_hide_cursor(scon);
    }
    SDL_SetWindowGrab(scon->real_window, SDL_TRUE);
    gui_grab = 1;
    sdl_update_caption(scon);
}

static void sdl_grab_end(struct sdl2_console *scon)
{
    SDL_SetWindowGrab(scon->real_window, SDL_FALSE);
    gui_grab = 0;
    sdl_show_cursor(scon);
    sdl_update_caption(scon);
}

static void absolute_mouse_grab(struct sdl2_console *scon)
{
    int mouse_x, mouse_y;
    int scr_w, scr_h;
    SDL_GetMouseState(&mouse_x, &mouse_y);
    SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);
    if (mouse_x > 0 && mouse_x < scr_w - 1 &&
        mouse_y > 0 && mouse_y < scr_h - 1) {
        sdl_grab_start(scon);
    }
}

static void sdl_mouse_mode_change(Notifier *notify, void *data)
{
    if (qemu_input_is_absolute(sdl2_console[0].dcl.con)) {
        if (!absolute_enabled) {
            absolute_enabled = 1;
            SDL_SetRelativeMouseMode(SDL_FALSE);
            absolute_mouse_grab(&sdl2_console[0]);
        }
    } else if (absolute_enabled) {
        if (!gui_fullscreen) {
            sdl_grab_end(&sdl2_console[0]);
        }
        absolute_enabled = 0;
    }
}

/*
 * surf_w/surf_h 必须与调用方把窗口坐标映射成 x/y 时使用的客户机尺寸一致：
 * 绝对指针事件最终按 x ∈ [0, surf_w] 归一化到 0..0x7FFF，如果这里用另一
 * 套尺寸（例如 scon->surface 的尺寸），归一化比例就和看得见的画面不一致，
 * 表现为光标偏移、屏幕边缘附近触控无效。GL scanout 下 scon->surface 也可
 * 能为 NULL，直接读 surface_width() 会解引用空指针。
 */
static void sdl_send_mouse_event(struct sdl2_console *scon, int dx, int dy,
                                 int x, int y, int state,
                                 int surf_w, int surf_h)
{
    static uint32_t bmap[INPUT_BUTTON__MAX] = {
        [INPUT_BUTTON_LEFT]       = SDL_BUTTON(SDL_BUTTON_LEFT),
        [INPUT_BUTTON_MIDDLE]     = SDL_BUTTON(SDL_BUTTON_MIDDLE),
        [INPUT_BUTTON_RIGHT]      = SDL_BUTTON(SDL_BUTTON_RIGHT),
        [INPUT_BUTTON_SIDE]       = SDL_BUTTON(SDL_BUTTON_X1),
        [INPUT_BUTTON_EXTRA]      = SDL_BUTTON(SDL_BUTTON_X2)
    };
    static uint32_t prev_state;

    if (prev_state != state) {
        qemu_input_update_buttons(scon->dcl.con, bmap, prev_state, state);
        prev_state = state;
    }

    if (qemu_input_is_absolute(scon->dcl.con)) {
        qemu_input_queue_abs(scon->dcl.con, INPUT_AXIS_X,
                             x, 0, surf_w);
        qemu_input_queue_abs(scon->dcl.con, INPUT_AXIS_Y,
                             y, 0, surf_h);
    } else {
        if (guest_cursor) {
            x -= guest_x;
            y -= guest_y;
            guest_x += x;
            guest_y += y;
            dx = x;
            dy = y;
        }
        qemu_input_queue_rel(scon->dcl.con, INPUT_AXIS_X, dx);
        qemu_input_queue_rel(scon->dcl.con, INPUT_AXIS_Y, dy);
    }
    qemu_input_event_sync();
}

static void toggle_full_screen(struct sdl2_console *scon)
{
    gui_fullscreen = !gui_fullscreen;
    if (gui_fullscreen) {
        SDL_SetWindowFullscreen(scon->real_window,
                                SDL_WINDOW_FULLSCREEN_DESKTOP);
        gui_saved_grab = gui_grab;
        sdl_grab_start(scon);
    } else {
        if (!gui_saved_grab) {
            sdl_grab_end(scon);
        }
        SDL_SetWindowFullscreen(scon->real_window, 0);
    }
    sdl2_redraw(scon);
}

static int get_mod_state(void)
{
    SDL_Keymod mod = SDL_GetModState();

    if (alt_grab) {
        return (mod & (gui_grab_code | KMOD_LSHIFT)) ==
            (gui_grab_code | KMOD_LSHIFT);
    } else if (ctrl_grab) {
        return (mod & KMOD_RCTRL) == KMOD_RCTRL;
    } else {
        return (mod & gui_grab_code) == gui_grab_code;
    }
}

static void handle_keydown(SDL_Event *ev)
{
    int win;
    struct sdl2_console *scon = get_scon_from_window(ev->key.windowID);
    int gui_key_modifier_pressed = get_mod_state();

    if (!scon) {
        return;
    }

    scon->gui_keysym = false;

    if (!scon->ignore_hotkeys && gui_key_modifier_pressed && !ev->key.repeat) {
        switch (ev->key.keysym.scancode) {
        case SDL_SCANCODE_2:
        case SDL_SCANCODE_3:
        case SDL_SCANCODE_4:
        case SDL_SCANCODE_5:
        case SDL_SCANCODE_6:
        case SDL_SCANCODE_7:
        case SDL_SCANCODE_8:
        case SDL_SCANCODE_9:
            if (gui_grab) {
                sdl_grab_end(scon);
            }

            win = ev->key.keysym.scancode - SDL_SCANCODE_1;
            if (win < sdl2_num_outputs) {
                sdl2_console[win].hidden = !sdl2_console[win].hidden;
                if (sdl2_console[win].real_window) {
                    if (sdl2_console[win].hidden) {
                        SDL_HideWindow(sdl2_console[win].real_window);
                    } else {
                        SDL_ShowWindow(sdl2_console[win].real_window);
                    }
                }
                sdl2_release_modifiers(scon);
                scon->gui_keysym = true;
            }
            break;
        case SDL_SCANCODE_F:
            toggle_full_screen(scon);
            scon->gui_keysym = true;
            break;
        case SDL_SCANCODE_G:
            scon->gui_keysym = true;
            if (!gui_grab) {
                sdl_grab_start(scon);
            } else if (!gui_fullscreen) {
                sdl_grab_end(scon);
            }
            break;
        case SDL_SCANCODE_0:
            sdl2_window_resize(scon);
            if (!scon->opengl) {
                /* re-create scon->texture */
                sdl2_2d_switch(&scon->dcl, scon->surface);
            }
            scon->gui_keysym = true;
            break;
#if 0
        case SDL_SCANCODE_KP_PLUS:
        case SDL_SCANCODE_KP_MINUS:
            if (!gui_fullscreen) {
                int scr_w, scr_h;
                int width, height;
                SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);

                width = MAX(scr_w + (ev->key.keysym.scancode ==
                                     SDL_SCANCODE_KP_PLUS ? 50 : -50),
                            160);
                height = (surface_height(scon->surface) * width) /
                    surface_width(scon->surface);
                fprintf(stderr, "%s: scale to %dx%d\n",
                        __func__, width, height);
                sdl_scale(scon, width, height);
                sdl2_redraw(scon);
                scon->gui_keysym = true;
            }
#endif
        default:
            break;
        }
    }
    if (!scon->gui_keysym) {
        sdl2_process_key(scon, &ev->key);
    }
}

static void handle_keyup(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->key.windowID);

    if (!scon) {
        return;
    }

    scon->ignore_hotkeys = false;
    sdl2_process_key(scon, &ev->key);
}

static void handle_textinput(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->text.windowID);
    QemuConsole *con = scon ? scon->dcl.con : NULL;

    if (!con) {
        return;
    }

    if (!scon->gui_keysym && QEMU_IS_TEXT_CONSOLE(con)) {
        qemu_text_console_put_string(QEMU_TEXT_CONSOLE(con), ev->text.text, strlen(ev->text.text));
    }
}

/*
 * Compute the on-window rectangle where the guest surface is actually drawn,
 * accounting for limbo_sdl_scale_mode (stretch / keep-aspect / 1:1).  All
 * three scale modes (sdl2-2d.c ::limbo_sdl_scale_dst_rect, sdl2-gl.c
 * ::limbo_sdl_gl_apply_viewport, sdl2-gl.c ::limbo_sdl_gl_scanout_rect) agree
 * on this rectangle; input paths must use the same math so window
 * coordinates map to the visible guest area instead of the whole window.
 *
 * Returns dst_x/dst_y/dst_w/dst_h (the guest rect within the window); the
 * scale_mode < 0 default is "keep aspect".
 */
#ifdef __LIMBO__
static void limbo_compute_letterbox(int scr_w, int scr_h,
                                    int surf_w, int surf_h,
                                    int *out_x, int *out_y,
                                    int *out_w, int *out_h)
{
    int mode = limbo_sdl_scale_mode < 0 ? 1 : limbo_sdl_scale_mode;
    int dst_x = 0, dst_y = 0, dst_w = scr_w, dst_h = scr_h;

    if (scr_w <= 0 || scr_h <= 0 || surf_w <= 0 || surf_h <= 0) {
        goto out;
    }

    switch (mode) {
    case 0: /* stretch to fill — no letterbox */
        break;
    case 2: /* 1:1, centered and clipped */
        dst_w = MIN(surf_w, scr_w);
        dst_h = MIN(surf_h, scr_h);
        dst_x = (scr_w - dst_w) / 2;
        dst_y = (scr_h - dst_h) / 2;
        break;
    default: { /* keep aspect ratio, centered */
        double scale = MIN((double)scr_w / surf_w, (double)scr_h / surf_h);

        dst_w = (int)(surf_w * scale + 0.5);
        dst_h = (int)(surf_h * scale + 0.5);
        dst_x = (scr_w - dst_w) / 2;
        dst_y = (scr_h - dst_h) / 2;
        break;
    }
    }
out:
    if (out_x) *out_x = dst_x;
    if (out_y) *out_y = dst_y;
    if (out_w) *out_w = dst_w;
    if (out_h) *out_h = dst_h;
}
#endif /* __LIMBO__ */

/*
 * Feed one SDL finger event to the QEMU input layer.  The guest device is
 * whatever implements INPUT_EVENT_MASK_MTT (e.g. virtio-multitouch-pci);
 * without such a device qemu_input_event_send() simply drops the events.
 */
static void sdl_send_touch_event(struct sdl2_console *scon,
                                 SDL_TouchFingerEvent *tev,
                                 InputMultiTouchType type)
{
    int scr_w = 0, scr_h = 0;
    int surf_w, surf_h;
    int dst_x = 0, dst_y = 0, dst_w, dst_h;
    int x, y, slot;

    if (!scon || !scon->real_window || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);
    if (scon->surface) {
        surf_w = surface_width(scon->surface);
        surf_h = surface_height(scon->surface);
    } else {
        surf_w = 0;
        surf_h = 0;
    }
#ifdef CONFIG_OPENGL
    if (scon->scanout_mode) {
        surf_w = scon->guest_fb.width;
        surf_h = scon->guest_fb.height;
    }
#endif
    if (scr_w <= 0 || scr_h <= 0 || surf_w <= 0 || surf_h <= 0) {
        return;
    }

#ifdef __LIMBO__
    limbo_compute_letterbox(scr_w, scr_h, surf_w, surf_h,
                            &dst_x, &dst_y, &dst_w, &dst_h);
#else
    dst_x = 0; dst_y = 0; dst_w = scr_w; dst_h = scr_h;
#endif

    x = (int64_t)((int)(tev->x * scr_w) - dst_x) * surf_w / dst_w;
    y = (int64_t)((int)(tev->y * scr_h) - dst_y) * surf_h / dst_h;
    x = MAX(0, MIN(x, surf_w - 1));
    y = MAX(0, MIN(y, surf_h - 1));

    /* The Android SDL backend uses the pointer id as the finger id. */
    slot = (int)tev->fingerId;
    if (slot < 0) {
        slot = 0;
    } else if (slot >= INPUT_EVENT_SLOTS_MAX) {
        slot = INPUT_EVENT_SLOTS_MAX - 1;
    }

    /* TODO(debug): 临时日志，定位多指失效后删除 */
    if (type != INPUT_MULTI_TOUCH_TYPE_UPDATE) {
        fprintf(stderr, "LIMBO-TOUCH qemu-sdl: type=%d finger=%lld slot=%d x=%d y=%d\n",
                (int)type, (long long)tev->fingerId, slot, x, y);
    }

    console_handle_touch_event(scon->dcl.con, touch_slots, slot,
                               surf_w, surf_h, x, y, type, NULL);
}

static void handle_fingerevent(SDL_Event *ev)
{
    /* SDL 2.0.8 touch events carry no windowID; Android uses one window. */
    struct sdl2_console *scon;
    InputMultiTouchType type;

    if (sdl2_num_outputs <= 0) {
        return;
    }
    scon = &sdl2_console[0];

    switch (ev->type) {
    case SDL_FINGERDOWN:
        type = INPUT_MULTI_TOUCH_TYPE_BEGIN;
        break;
    case SDL_FINGERMOTION:
        type = INPUT_MULTI_TOUCH_TYPE_UPDATE;
        break;
    case SDL_FINGERUP:
        type = INPUT_MULTI_TOUCH_TYPE_END;
        break;
    default:
        return;
    }

    sdl_send_touch_event(scon, &ev->tfinger, type);
}

static void handle_mousemotion(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->motion.windowID);
    int scr_w, scr_h, surf_w, surf_h, x, y, dx, dy;
    int dst_x = 0, dst_y = 0, dst_w, dst_h;

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

#ifdef __LIMBO__
    /*
     * Touch is already delivered as SDL_FINGER* (see handle_fingerevent()).
     * SDL's Android backend additionally synthesizes mouse events from the
     * same touch; forwarding those too would give guests that own both a
     * multitouch and a pointer device duplicate input.
     */
    if (ev->motion.which == SDL_TOUCH_MOUSEID &&
        qemu_input_is_multitouch(scon->dcl.con)) {
        return;
    }
#endif

    SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);
    if (scon->surface) {
        surf_w = surface_width(scon->surface);
        surf_h = surface_height(scon->surface);
    } else {
        surf_w = 0;
        surf_h = 0;
    }
#ifdef CONFIG_OPENGL
    if (scon->scanout_mode) {
        surf_w = scon->guest_fb.width;
        surf_h = scon->guest_fb.height;
    }
#endif
    if (scr_w <= 0 || scr_h <= 0 || surf_w <= 0 || surf_h <= 0) {
        return;
    }

#ifdef __LIMBO__
    /*
     * 先算 letterbox 矩形，grab 边缘判定和坐标映射都要用它。
     * 客户机画面在窗口里实际画在 dst_x..dst_x+dst_w / dst_y..dst_y+dst_h；
     * 客户机之外的区域是黑边（或拉伸时覆盖整个窗口）。
     */
    limbo_compute_letterbox(scr_w, scr_h, surf_w, surf_h,
                            &dst_x, &dst_y, &dst_w, &dst_h);
#else
    dst_x = 0; dst_y = 0; dst_w = scr_w; dst_h = scr_h;
#endif

    if (qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
        /*
         * grab 的触发/释放要用 letterbox 矩形的边缘，不是整个窗口边缘：
         * 等比 / 1:1 缩放模式下窗口四周有黑边，用户手指落在黑边上不应该
         * 影响 grab 状态，只有进入/离开实际显示区域才该切换 grab。
         */
        int left   = dst_x;
        int top    = dst_y;
        int right  = dst_x + dst_w - 1;
        int bottom = dst_y + dst_h - 1;

        if (gui_grab && !gui_fullscreen
            && (ev->motion.x == left || ev->motion.y == top ||
                ev->motion.x == right || ev->motion.y == bottom)) {
            sdl_grab_end(scon);
        }
        if (!gui_grab &&
            (ev->motion.x > left && ev->motion.x < right &&
             ev->motion.y > top && ev->motion.y < bottom)) {
            sdl_grab_start(scon);
        }
    }

    /*
     * Absolute coords are in window pixels; subtract the letterbox offset and
     * then scale into the guest surface.  Relative deltas only need scaling
     * (the letterbox is a pure translation, it does not affect deltas).
     */
    x = (int64_t)(ev->motion.x - dst_x) * surf_w / dst_w;
    y = (int64_t)(ev->motion.y - dst_y) * surf_h / dst_h;
    x = MAX(0, MIN(x, surf_w - 1));
    y = MAX(0, MIN(y, surf_h - 1));
    dx = (int64_t)ev->motion.xrel * surf_w / dst_w;
    dy = (int64_t)ev->motion.yrel * surf_h / dst_h;
    if (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
        sdl_send_mouse_event(scon, dx, dy, x, y, ev->motion.state,
                             surf_w, surf_h);
    }
}

static void handle_mousebutton(SDL_Event *ev)
{
    int buttonstate = SDL_GetMouseState(NULL, NULL);
    SDL_MouseButtonEvent *bev;
    struct sdl2_console *scon = get_scon_from_window(ev->button.windowID);
    int scr_w, scr_h, surf_w, surf_h, x, y;
    int dst_x = 0, dst_y = 0, dst_w, dst_h;

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    bev = &ev->button;
#ifdef __LIMBO__
    /* See the matching filter in handle_mousemotion(). */
    if (bev->which == SDL_TOUCH_MOUSEID &&
        qemu_input_is_multitouch(scon->dcl.con)) {
        return;
    }
#endif
    SDL_GetWindowSize(scon->real_window, &scr_w, &scr_h);
    if (scon->surface) {
        surf_w = surface_width(scon->surface);
        surf_h = surface_height(scon->surface);
    } else {
        surf_w = 0;
        surf_h = 0;
    }
#ifdef CONFIG_OPENGL
    if (scon->scanout_mode) {
        surf_w = scon->guest_fb.width;
        surf_h = scon->guest_fb.height;
    }
#endif
    if (scr_w <= 0 || scr_h <= 0 || surf_w <= 0 || surf_h <= 0) {
        return;
    }

#ifdef __LIMBO__
    limbo_compute_letterbox(scr_w, scr_h, surf_w, surf_h,
                            &dst_x, &dst_y, &dst_w, &dst_h);
#else
    dst_x = 0; dst_y = 0; dst_w = scr_w; dst_h = scr_h;
#endif

    x = (int64_t)(bev->x - dst_x) * surf_w / dst_w;
    y = (int64_t)(bev->y - dst_y) * surf_h / dst_h;
    x = MAX(0, MIN(x, surf_w - 1));
    y = MAX(0, MIN(y, surf_h - 1));

    if (!gui_grab && !qemu_input_is_absolute(scon->dcl.con)) {
        if (ev->type == SDL_MOUSEBUTTONUP && bev->button == SDL_BUTTON_LEFT) {
            /* start grabbing all events */
            sdl_grab_start(scon);
        }
    } else {
        if (ev->type == SDL_MOUSEBUTTONDOWN) {
            buttonstate |= SDL_BUTTON(bev->button);
        } else {
            buttonstate &= ~SDL_BUTTON(bev->button);
        }
        sdl_send_mouse_event(scon, 0, 0, x, y, buttonstate, surf_w, surf_h);
    }
}

static void handle_mousewheel(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->wheel.windowID);
    SDL_MouseWheelEvent *wev = &ev->wheel;
    InputButton btn;

    if (!scon || !qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    if (wev->y > 0) {
        btn = INPUT_BUTTON_WHEEL_UP;
    } else if (wev->y < 0) {
        btn = INPUT_BUTTON_WHEEL_DOWN;
    } else if (wev->x < 0) {
        btn = INPUT_BUTTON_WHEEL_RIGHT;
    } else if (wev->x > 0) {
        btn = INPUT_BUTTON_WHEEL_LEFT;
    } else {
        return;
    }

    qemu_input_queue_btn(scon->dcl.con, btn, true);
    qemu_input_event_sync();
    qemu_input_queue_btn(scon->dcl.con, btn, false);
    qemu_input_event_sync();
}

static void handle_windowevent(SDL_Event *ev)
{
    struct sdl2_console *scon = get_scon_from_window(ev->window.windowID);
    bool allow_close = true;

    if (!scon) {
        return;
    }

    switch (ev->window.event) {
    case SDL_WINDOWEVENT_RESIZED:
        {
            QemuUIInfo info;
            memset(&info, 0, sizeof(info));
            info.width = ev->window.data1;
            info.height = ev->window.data2;
            dpy_set_ui_info(scon->dcl.con, &info, true);
        }
        sdl2_redraw(scon);
        break;
    case SDL_WINDOWEVENT_EXPOSED:
        sdl2_redraw(scon);
        break;
    case SDL_WINDOWEVENT_FOCUS_GAINED:
        /* fall through */
    case SDL_WINDOWEVENT_ENTER:
        if (!gui_grab && (qemu_input_is_absolute(scon->dcl.con) || absolute_enabled)) {
            absolute_mouse_grab(scon);
        }
        /* If a new console window opened using a hotkey receives the
         * focus, SDL sends another KEYDOWN event to the new window,
         * closing the console window immediately after.
         *
         * Work around this by ignoring further hotkey events until a
         * key is released.
         */
        scon->ignore_hotkeys = get_mod_state();
        break;
    case SDL_WINDOWEVENT_FOCUS_LOST:
        if (gui_grab && !gui_fullscreen) {
            sdl_grab_end(scon);
        }
        break;
    case SDL_WINDOWEVENT_RESTORED:
        update_displaychangelistener(&scon->dcl, GUI_REFRESH_INTERVAL_DEFAULT);
        break;
    case SDL_WINDOWEVENT_MINIMIZED:
        update_displaychangelistener(&scon->dcl, 500);
        break;
    case SDL_WINDOWEVENT_CLOSE:
        if (qemu_console_is_graphic(scon->dcl.con)) {
            if (scon->opts->has_window_close && !scon->opts->window_close) {
                allow_close = false;
            }
            if (allow_close) {
                shutdown_action = SHUTDOWN_ACTION_POWEROFF;
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
            }
        } else {
            SDL_HideWindow(scon->real_window);
            scon->hidden = true;
        }
        break;
    case SDL_WINDOWEVENT_SHOWN:
        scon->hidden = false;
        break;
    case SDL_WINDOWEVENT_HIDDEN:
        scon->hidden = true;
        break;
    }
}

#ifdef __LIMBO__
/*
 * 把 limbo_sdl_refresh_rate（Hz）同步到 QemuUIInfo.refresh_rate（mHz），
 * 让 QEMU monitor / guest 能拿到当前实际刷新率。
 * 仿照 GTK 后端的 gd_set_ui_refresh_rate()。
 */
static void sdl2_set_ui_refresh_rate(struct sdl2_console *scon)
{
    QemuUIInfo info;
    uint32_t mhz;

    if (!dpy_ui_info_supported(scon->dcl.con)) {
        return;
    }
    if (limbo_sdl_refresh_rate <= 0) {
        mhz = 0;
    } else {
        mhz = (uint32_t)limbo_sdl_refresh_rate * 1000; /* Hz -> mHz */
    }

    info = *dpy_get_ui_info(scon->dcl.con);
    info.refresh_rate = mhz;
    dpy_set_ui_info(scon->dcl.con, &info, true);
}
#endif

void sdl2_poll_events(struct sdl2_console *scon)
{
    SDL_Event ev1, *ev = &ev1;
    bool allow_close = true;
    int idle = 1;

    if (scon->last_vm_running != runstate_is_running()) {
        scon->last_vm_running = runstate_is_running();
        sdl_update_caption(scon);
    }

#ifdef __LIMBO__
    /*
     * 检测 limbo_sdl_refresh_rate 是否变化：
     * Java 侧通过 set_qemu_var("limbo_sdl_refresh_rate", hz) 下发后，
     * 这里在事件循环里第一时间同步 ui_info.refresh_rate 给 QEMU monitor/guest。
     * 和 sdl2-2d.c / sdl2-gl.c 里检测 scale mode 变化的模式相同。
     */
    {
        static int limbo_last_sdl_refresh_rate = -999;

        if (limbo_last_sdl_refresh_rate != limbo_sdl_refresh_rate) {
            limbo_last_sdl_refresh_rate = limbo_sdl_refresh_rate;
            sdl2_set_ui_refresh_rate(scon);
        }
    }
#endif

    while (SDL_PollEvent(ev)) {
        switch (ev->type) {
        case SDL_KEYDOWN:
            idle = 0;
            handle_keydown(ev);
            break;
        case SDL_KEYUP:
            idle = 0;
            handle_keyup(ev);
            break;
        case SDL_TEXTINPUT:
            idle = 0;
            handle_textinput(ev);
            break;
        case SDL_QUIT:
            if (scon->opts->has_window_close && !scon->opts->window_close) {
                allow_close = false;
            }
            if (allow_close) {
                shutdown_action = SHUTDOWN_ACTION_POWEROFF;
                qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_UI);
            }
            break;
        case SDL_MOUSEMOTION:
            idle = 0;
            handle_mousemotion(ev);
            break;
        case SDL_MOUSEBUTTONDOWN:
        case SDL_MOUSEBUTTONUP:
            idle = 0;
            handle_mousebutton(ev);
            break;
        case SDL_MOUSEWHEEL:
            idle = 0;
            handle_mousewheel(ev);
            break;
        case SDL_FINGERDOWN:
        case SDL_FINGERMOTION:
        case SDL_FINGERUP:
            idle = 0;
            handle_fingerevent(ev);
            break;
        case SDL_WINDOWEVENT:
            handle_windowevent(ev);
            break;
        default:
            break;
        }
    }

    if (idle) {
        if (scon->idle_counter < SDL2_MAX_IDLE_COUNT) {
            scon->idle_counter++;
            if (scon->idle_counter >= SDL2_MAX_IDLE_COUNT) {
#ifdef __LIMBO__
                scon->dcl.update_interval = limbo_sdl_refresh_interval(true);
#else
                scon->dcl.update_interval = GUI_REFRESH_INTERVAL_DEFAULT;
#endif
            }
        }
    } else {
        scon->idle_counter = 0;
#ifdef __LIMBO__
        scon->dcl.update_interval = limbo_sdl_refresh_interval(false);
#else
        scon->dcl.update_interval = SDL2_REFRESH_INTERVAL_BUSY;
#endif
    }
}

static void sdl_mouse_warp(DisplayChangeListener *dcl,
                           int x, int y, bool on)
{
    struct sdl2_console *scon = container_of(dcl, struct sdl2_console, dcl);

    if (!qemu_console_is_graphic(scon->dcl.con)) {
        return;
    }

    if (on) {
        if (!guest_cursor) {
            sdl_show_cursor(scon);
        }
        if (gui_grab || qemu_input_is_absolute(scon->dcl.con) || absolute_enabled) {
            SDL_SetCursor(guest_sprite);
            if (!qemu_input_is_absolute(scon->dcl.con) && !absolute_enabled) {
                SDL_WarpMouseInWindow(scon->real_window, x, y);
            }
        }
    } else if (gui_grab) {
        sdl_hide_cursor(scon);
    }
    guest_cursor = on;
    guest_x = x, guest_y = y;
}

static void sdl_mouse_define(DisplayChangeListener *dcl,
                             QEMUCursor *c)
{

    if (guest_sprite) {
        SDL_FreeCursor(guest_sprite);
    }

    if (guest_sprite_surface) {
        SDL_FreeSurface(guest_sprite_surface);
    }

    guest_sprite_surface =
        SDL_CreateRGBSurfaceFrom(c->data, c->width, c->height, 32, c->width * 4,
                                 0xff0000, 0x00ff00, 0xff, 0xff000000);

    if (!guest_sprite_surface) {
        fprintf(stderr, "Failed to make rgb surface from %p\n", c);
        return;
    }
    guest_sprite = SDL_CreateColorCursor(guest_sprite_surface,
                                         c->hot_x, c->hot_y);
    if (!guest_sprite) {
        /* 某些后端（如 Android）根本不支持彩色光标，只提示一次避免刷屏。 */
        static bool color_cursor_warned;
        if (!color_cursor_warned) {
            color_cursor_warned = true;
            fprintf(stderr, "Failed to make color cursor from %p\n", c);
        }
        return;
    }
    if (guest_cursor &&
        (gui_grab || qemu_input_is_absolute(dcl->con) || absolute_enabled)) {
        SDL_SetCursor(guest_sprite);
    }
}

static void sdl_cleanup(void)
{
    if (guest_sprite) {
        SDL_FreeCursor(guest_sprite);
    }
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
}

static const DisplayChangeListenerOps dcl_2d_ops = {
    .dpy_name             = "sdl2-2d",
    .dpy_gfx_update       = sdl2_2d_update,
    .dpy_gfx_switch       = sdl2_2d_switch,
    .dpy_gfx_check_format = sdl2_2d_check_format,
    .dpy_refresh          = sdl2_2d_refresh,
    .dpy_mouse_set        = sdl_mouse_warp,
    .dpy_cursor_define    = sdl_mouse_define,
};

#ifdef CONFIG_OPENGL
static const DisplayChangeListenerOps dcl_gl_ops = {
    .dpy_name                = "sdl2-gl",
    .dpy_gfx_update          = sdl2_gl_update,
    .dpy_gfx_switch          = sdl2_gl_switch,
    .dpy_gfx_check_format    = console_gl_check_format,
    .dpy_refresh             = sdl2_gl_refresh,
    .dpy_mouse_set           = sdl_mouse_warp,
    .dpy_cursor_define       = sdl_mouse_define,

    .dpy_gl_scanout_disable  = sdl2_gl_scanout_disable,
    .dpy_gl_scanout_texture  = sdl2_gl_scanout_texture,
    .dpy_gl_update           = sdl2_gl_scanout_flush,

#ifdef CONFIG_GBM
    .dpy_gl_scanout_dmabuf   = sdl2_gl_scanout_dmabuf,
    .dpy_gl_release_dmabuf   = sdl2_gl_release_dmabuf,
    .dpy_has_dmabuf          = sdl2_gl_has_dmabuf,
#endif
};

static bool
sdl2_gl_is_compatible_dcl(DisplayGLCtx *dgc,
                          DisplayChangeListener *dcl)
{
    return dcl->ops == &dcl_gl_ops;
}

static const DisplayGLCtxOps gl_ctx_ops = {
    .dpy_gl_ctx_is_compatible_dcl = sdl2_gl_is_compatible_dcl,
    .dpy_gl_ctx_create       = sdl2_gl_create_context,
    .dpy_gl_ctx_destroy      = sdl2_gl_destroy_context,
    .dpy_gl_ctx_make_current = sdl2_gl_make_context_current,
};
#endif

static void sdl2_display_early_init(DisplayOptions *o)
{
    assert(o->type == DISPLAY_TYPE_SDL);
    if (o->has_gl && o->gl) {
#ifdef CONFIG_OPENGL
        display_opengl = 1;
#endif
    }
}

static void sdl2_set_hint_x11_force_egl(void)
{
#if defined(SDL_HINT_VIDEO_X11_FORCE_EGL) && defined(CONFIG_OPENGL) && \
    defined(CONFIG_X11)
    Display *x_disp = XOpenDisplay(NULL);
    EGLDisplay egl_display;

    if (!x_disp) {
        return;
    }

    /* Prefer EGL over GLX to get dma-buf support. */
    egl_display = eglGetDisplay((EGLNativeDisplayType)x_disp);

    if (egl_display != EGL_NO_DISPLAY) {
        /*
         * Setting X11_FORCE_EGL hint doesn't make SDL to prefer X11 over
         * Wayland. SDL will use Wayland driver even if XWayland presents.
         * It's always safe to set the hint even if X11 is not used by SDL.
         * SDL will work regardless of the hint.
         */
        SDL_SetHint(SDL_HINT_VIDEO_X11_FORCE_EGL, "1");
        eglTerminate(egl_display);
    }

    XCloseDisplay(x_disp);
#endif
}

static void sdl2_display_init(DisplayState *ds, DisplayOptions *o)
{
    uint8_t data = 0;
    int i;
    SDL_SysWMinfo info;
    SDL_Surface *icon = NULL;
    char *dir;

    assert(o->type == DISPLAY_TYPE_SDL);

    if (SDL_GetHintBoolean("QEMU_ENABLE_SDL_LOGGING", SDL_FALSE)) {
        SDL_LogSetAllPriority(SDL_LOG_PRIORITY_VERBOSE);
    }

    if (SDL_Init(SDL_INIT_VIDEO)) {
        fprintf(stderr, "Could not initialize SDL(%s) - exiting\n",
                SDL_GetError());
        exit(1);
    }
#ifdef SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR /* only available since SDL 2.0.8 */
    SDL_SetHint(SDL_HINT_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR, "0");
#endif
    SDL_SetHint(SDL_HINT_GRAB_KEYBOARD, "1");
#ifdef SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED
    SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0");
#endif
    SDL_SetHint(SDL_HINT_WINDOWS_NO_CLOSE_ON_ALT_F4, "1");
    sdl2_set_hint_x11_force_egl();
    SDL_EnableScreenSaver();
    memset(&info, 0, sizeof(info));
    SDL_VERSION(&info.version);

    gui_fullscreen = o->has_full_screen && o->full_screen;

    if (o->u.sdl.has_grab_mod) {
        if (o->u.sdl.grab_mod == HOT_KEY_MOD_LSHIFT_LCTRL_LALT) {
            alt_grab = true;
        } else if (o->u.sdl.grab_mod == HOT_KEY_MOD_RCTRL) {
            ctrl_grab = true;
        }
    }

    for (i = 0;; i++) {
        QemuConsole *con = qemu_console_lookup_by_index(i);
        if (!con) {
            break;
        }
    }
    sdl2_num_outputs = i;
    if (sdl2_num_outputs == 0) {
        return;
    }
#ifdef __ANDROID__
    /* 唯一窗口默认显示第一块图形显卡（控制台 0）。 */
    for (i = 0; i < sdl2_num_outputs; i++) {
        QemuConsole *con = qemu_console_lookup_by_index(i);

        if (qemu_console_is_graphic(con)) {
            sdl2_active_idx = i;
            break;
        }
    }
    if (sdl2_active_idx < 0) {
        sdl2_active_idx = 0;
    }
#endif
    for (i = 0; i < INPUT_EVENT_SLOTS_MAX; i++) {
        touch_slots[i].tracking_id = -1;
    }
    sdl2_console = g_new0(struct sdl2_console, sdl2_num_outputs);
    for (i = 0; i < sdl2_num_outputs; i++) {
        QemuConsole *con = qemu_console_lookup_by_index(i);
        assert(con != NULL);
        if (!qemu_console_is_graphic(con) &&
            qemu_console_get_index(con) != 0) {
            sdl2_console[i].hidden = true;
        }
        sdl2_console[i].idx = i;
        sdl2_console[i].opts = o;
#ifdef CONFIG_OPENGL
        sdl2_console[i].opengl = display_opengl;
        sdl2_console[i].dcl.ops = display_opengl ? &dcl_gl_ops : &dcl_2d_ops;
        sdl2_console[i].dgc.ops = display_opengl ? &gl_ctx_ops : NULL;
#else
        sdl2_console[i].opengl = 0;
        sdl2_console[i].dcl.ops = &dcl_2d_ops;
#endif
        sdl2_console[i].dcl.con = con;
        sdl2_console[i].kbd = qkbd_state_init(con);
#ifdef CONFIG_OPENGL
        if (display_opengl) {
            if (qemu_console_is_graphic(con) && !console_has_gl(con)) {
                /*
                 * 未显示的显卡也要拿到 GL 上下文，否则 virtio-gpu 会把客户机
                 * 的 virgl/blob 上下文创建当作"没有 GL 显示后端"而拒绝，
                 * 切换过去时画面是空的。
                 */
                qemu_console_set_display_gl_ctx(con, &sdl2_console[i].dgc);
            }
#ifdef __ANDROID__
            if (i == sdl2_active_idx) {
                /* 只有当前显示的控制台能建窗口（探测 dmabuf 用） */
                sdl2_gl_console_init(&sdl2_console[i]);
            }
#else
            sdl2_gl_console_init(&sdl2_console[i]);
#endif
        }
#endif
#ifdef __ANDROID__
        if (i != sdl2_active_idx) {
            /* 见 sdl2_active_idx 的注释：其余控制台不注册监听器。 */
            continue;
        }
#endif
        register_displaychangelistener(&sdl2_console[i].dcl);

#if defined(SDL_VIDEO_DRIVER_WINDOWS) || defined(SDL_VIDEO_DRIVER_X11)
        if (SDL_GetWindowWMInfo(sdl2_console[i].real_window, &info)) {
#if defined(SDL_VIDEO_DRIVER_WINDOWS)
            qemu_console_set_window_id(con, (uintptr_t)info.info.win.window);
#elif defined(SDL_VIDEO_DRIVER_X11)
            qemu_console_set_window_id(con, info.info.x11.window);
#endif
        }
#endif
    }

#ifdef CONFIG_SDL_IMAGE
    dir = get_relocated_path(CONFIG_QEMU_ICONDIR "/hicolor/128x128/apps/qemu.png");
    icon = IMG_Load(dir);
#else
    /* Load a 32x32x4 image. White pixels are transparent. */
    dir = get_relocated_path(CONFIG_QEMU_ICONDIR "/hicolor/32x32/apps/qemu.bmp");
    icon = SDL_LoadBMP(dir);
    if (icon) {
        uint32_t colorkey = SDL_MapRGB(icon->format, 255, 255, 255);
        SDL_SetColorKey(icon, SDL_TRUE, colorkey);
    }
#endif
    g_free(dir);
    if (icon) {
        SDL_SetWindowIcon(sdl2_console[0].real_window, icon);
    }

    mouse_mode_notifier.notify = sdl_mouse_mode_change;
    qemu_add_mouse_mode_change_notifier(&mouse_mode_notifier);

    sdl_cursor_hidden = SDL_CreateCursor(&data, &data, 8, 1, 0, 0);
    sdl_cursor_normal = SDL_GetCursor();

    if (gui_fullscreen) {
        sdl_grab_start(&sdl2_console[0]);
    }

    atexit(sdl_cleanup);

    /* SDL's event polling (in dpy_refresh) must happen on the main thread. */
    qemu_main = NULL;
}

#ifdef __ANDROID__
/*
 * 把唯一的 SDL 窗口从当前控制台切到下一块（delta > 0）/ 上一块（delta < 0）
 * 显卡。ramfb 只负责固件阶段的画面，客户机装上 virtio-gpu 驱动后输出会转到
 * 另一个控制台，需要由这里把画面换过去。
 *
 * 窗口本身不销毁重建（Android 只允许一个窗口，而且重建窗口会让 virtio-gpu
 * 持有的 GL 上下文失效），只把窗口所属的显示监听器重新绑定到目标控制台。
 * register_displaychangelistener() 会立刻用目标控制台当前的画面调用
 * dpy_gfx_switch，窗口里的纹理随之更新。
 */
static bool sdl2_switch_console(int delta)
{
    struct sdl2_console *scon;
    QemuConsole *old, *next;

    if (sdl2_num_outputs <= 0 || !sdl2_console || sdl2_active_idx < 0) {
        return false;
    }
    scon = &sdl2_console[sdl2_active_idx];
    old = scon->dcl.con;
    next = qemu_console_lookup_next_graphic(old, delta);
    if (!next || next == old) {
        return false;
    }
    if (!qemu_console_can_display(next, &scon->dcl)) {
        /* 目标控制台要求 SDL 提供不了的能力（例如 DMABUF），保持原画面 */
        return false;
    }

    unregister_displaychangelistener(&scon->dcl);
    scon->dcl.con = next;
    /* 键盘状态里记的是旧控制台，切过去时要跟着换，避免按键发错地方。 */
    qkbd_state_switch_console(scon->kbd, next);
    register_displaychangelistener(&scon->dcl);
    graphic_hw_update(next);
    return true;
}
#endif

static QemuDisplay qemu_display_sdl2 = {
    .type       = DISPLAY_TYPE_SDL,
    .early_init = sdl2_display_early_init,
    .init       = sdl2_display_init,
#ifdef __ANDROID__
    .switch_console = sdl2_switch_console,
#endif
};

static void register_sdl1(void)
{
    qemu_display_register(&qemu_display_sdl2);
}

type_init(register_sdl1);

#ifdef CONFIG_OPENGL
module_dep("ui-opengl");
#endif
