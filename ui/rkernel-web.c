/*
 * rKernel browser display and input bridge for QEMU.
 *
 * Copyright (c) 2026 rKernel contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * This file is an original rKernel implementation. It is compiled into QEMU
 * only for the browser build and deliberately exposes a very small ABI:
 * a stable framebuffer snapshot plus queued keyboard and reset requests.
 */

#include "qemu/osdep.h"
#include "qemu/module.h"
#include "qemu/notify.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "chardev/char.h"
#include "hw/char/serial.h"
#include "hw/core/cpu.h"
#include "system/cpus.h"
#include "system/runstate.h"
#include "system/system.h"
#include "ui/console.h"
#include "ui/input.h"

#include <stdatomic.h>

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif
#define RK_WEB_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define RK_WEB_EXPORT
#endif

#define RK_WEB_MAX_WIDTH 1920
#define RK_WEB_MAX_HEIGHT 1080
#define RK_WEB_BYTES_PER_PIXEL 4
#define RK_WEB_INPUT_CAPACITY 128
#define RK_WEB_SERIAL_INPUT_CAPACITY 4096
#define RK_WEB_REQUEST_INTERVAL_MS 1
#define RK_WEB_KEY_INPUT_INTERVAL_MS 10
#define RK_WEB_SERIAL_INPUT_INTERVAL_MS 50

typedef struct RkWebKeyEvent {
    uint16_t linux_keycode;
    uint8_t down;
} RkWebKeyEvent;

static DisplayChangeListener rk_web_dcl;
static uint8_t rk_web_framebuffer[RK_WEB_MAX_WIDTH * RK_WEB_MAX_HEIGHT *
                                  RK_WEB_BYTES_PER_PIXEL];
static _Atomic uint32_t rk_web_frame_generation;
static _Atomic uint32_t rk_web_frame_width;
static _Atomic uint32_t rk_web_frame_height;
static _Atomic uint32_t rk_web_frame_stride;
static _Atomic uint32_t rk_web_frame_format;
static _Atomic uint32_t rk_web_frame_damage_x;
static _Atomic uint32_t rk_web_frame_damage_y;
static _Atomic uint32_t rk_web_frame_damage_width;
static _Atomic uint32_t rk_web_frame_damage_height;
static _Atomic uint32_t rk_web_bridge_state;
static _Atomic uint32_t rk_web_interaction_generation;

static RkWebKeyEvent rk_web_input[RK_WEB_INPUT_CAPACITY];
static _Atomic uint32_t rk_web_input_head;
static _Atomic uint32_t rk_web_input_tail;
static int64_t rk_web_key_input_next_ms;
static _Atomic uint32_t rk_web_reset_requested;
static uint8_t rk_web_serial_input[RK_WEB_SERIAL_INPUT_CAPACITY];
static _Atomic uint32_t rk_web_serial_input_head;
static _Atomic uint32_t rk_web_serial_input_tail;
static _Atomic uint32_t rk_web_serial_irq_retriggers;
static int64_t rk_web_serial_input_next_ms;
static Chardev *rk_web_serial;
static QEMUTimer *rk_web_request_timer;

RK_WEB_EXPORT uintptr_t rk_web_frame_data(void);
RK_WEB_EXPORT uint32_t rk_web_frame_generation_get(void);
RK_WEB_EXPORT uint32_t rk_web_frame_width_get(void);
RK_WEB_EXPORT uint32_t rk_web_frame_height_get(void);
RK_WEB_EXPORT uint32_t rk_web_frame_stride_get(void);
RK_WEB_EXPORT uint32_t rk_web_frame_format_get(void);
RK_WEB_EXPORT uint32_t rk_web_bridge_state_get(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_generation_address(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_width_address(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_height_address(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_stride_address(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_format_address(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_damage_x_address(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_damage_y_address(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_damage_width_address(void);
RK_WEB_EXPORT uintptr_t rk_web_frame_damage_height_address(void);
RK_WEB_EXPORT uintptr_t rk_web_bridge_state_address(void);
RK_WEB_EXPORT uintptr_t rk_web_interaction_generation_address(void);
RK_WEB_EXPORT uint32_t rk_web_interaction_generation_get(void);
RK_WEB_EXPORT uint32_t rk_web_input_pending_get(void);
RK_WEB_EXPORT uintptr_t rk_web_input_address(void);
RK_WEB_EXPORT uintptr_t rk_web_input_head_address(void);
RK_WEB_EXPORT uintptr_t rk_web_input_tail_address(void);
RK_WEB_EXPORT uintptr_t rk_web_reset_requested_address(void);
RK_WEB_EXPORT uintptr_t rk_web_serial_input_address(void);
RK_WEB_EXPORT uintptr_t rk_web_serial_input_head_address(void);
RK_WEB_EXPORT uintptr_t rk_web_serial_input_tail_address(void);
RK_WEB_EXPORT uintptr_t rk_web_serial_irq_retriggers_address(void);
RK_WEB_EXPORT int rk_web_key_event(uint32_t linux_keycode, int down);
RK_WEB_EXPORT void rk_web_reset(void);

static void rk_web_kick_vcpus(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        cpu_exit(cpu);
    }
}

static void rk_web_drain_requests(void)
{
    uint32_t tail = atomic_load_explicit(&rk_web_input_tail,
                                         memory_order_relaxed);
    uint32_t head = atomic_load_explicit(&rk_web_input_head,
                                         memory_order_acquire);
    int64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    bool dispatched_key = false;

    /*
     * Keep press and release transitions on separate main-loop turns. A
     * browser normally queues both before this timer runs; injecting the
     * complete pair in one callback can outrun the emulated i8042/IRQ path
     * even though the shared browser ring itself drains successfully.
     */
    if (tail != head && now_ms >= rk_web_key_input_next_ms) {
        RkWebKeyEvent event = rk_web_input[tail];

        qemu_input_event_send_key_linux(rk_web_dcl.con,
                                        event.linux_keycode,
                                        event.down != 0);
        tail = (tail + 1) % RK_WEB_INPUT_CAPACITY;
        rk_web_key_input_next_ms = now_ms + RK_WEB_KEY_INPUT_INTERVAL_MS;
        dispatched_key = true;
    }
    atomic_store_explicit(&rk_web_input_tail, tail, memory_order_release);
    if (dispatched_key) {
        atomic_fetch_add_explicit(&rk_web_interaction_generation, 1,
                                  memory_order_release);
        rk_web_kick_vcpus();
    }

    if (atomic_exchange_explicit(&rk_web_reset_requested, 0,
                                 memory_order_acq_rel)) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_HOST_UI);
    }

    if (!rk_web_serial) {
        rk_web_serial = qemu_chr_find("rkernel-serial");
        if (rk_web_serial) {
            atomic_fetch_or_explicit(&rk_web_bridge_state, 1U << 5,
                                     memory_order_release);
        }
    }

    if (rk_web_serial) {
        uint32_t serial_tail = atomic_load_explicit(
            &rk_web_serial_input_tail, memory_order_relaxed);
        uint32_t serial_head = atomic_load_explicit(
            &rk_web_serial_input_head, memory_order_acquire);
        int64_t now_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        bool kick_serial = false;

        /*
         * Do not burst a complete browser submission into the emulated
         * UART.  In particular, a TTY handoff can leave only a small RX
         * window while the outgoing process is being reaped. Match the native
         * mixed-input harness's proven ten-millisecond pacing so the guest has
         * a scheduling opportunity between bytes and the remainder stays
         * recoverably queued here.
         */
        if (serial_tail != serial_head &&
            now_ms >= rk_web_serial_input_next_ms) {
            int writable = qemu_chr_be_can_write(rk_web_serial);

            if (writable > 0) {
                qemu_chr_be_write(rk_web_serial,
                                  &rk_web_serial_input[serial_tail], 1);
                serial_tail = (serial_tail + 1) %
                              RK_WEB_SERIAL_INPUT_CAPACITY;
                atomic_store_explicit(&rk_web_serial_input_tail, serial_tail,
                                      memory_order_release);
                atomic_fetch_add_explicit(&rk_web_interaction_generation, 1,
                                          memory_order_release);
                rk_web_serial_input_next_ms =
                    now_ms + RK_WEB_SERIAL_INPUT_INTERVAL_MS;
            } else if (serial_retrigger_pending_irq(rk_web_serial->fe)) {
                atomic_fetch_add_explicit(&rk_web_serial_irq_retriggers, 1,
                                          memory_order_relaxed);
                rk_web_serial_input_next_ms =
                    now_ms + RK_WEB_SERIAL_INPUT_INTERVAL_MS;
            }
            kick_serial = true;
        }
        /*
         * A full emulated UART means the guest must service its receive IRQ
         * before this queue can advance. Break translated execution after a
         * delivered byte or a due-but-blocked attempt. The deliberate pacing
         * interval itself needs no repeated CPU exits.
         */
        if (kick_serial) {
            rk_web_kick_vcpus();
        }
    }
}

static void rk_web_request_tick(void *opaque)
{
    (void)opaque;
    rk_web_drain_requests();
    timer_mod(rk_web_request_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME) +
              RK_WEB_REQUEST_INTERVAL_MS);
}

static void rk_web_copy_surface(DisplayChangeListener *dcl,
                                int damage_x, int damage_y,
                                int damage_width, int damage_height)
{
    DisplaySurface *surface = qemu_console_surface(dcl->con);
    uint32_t width;
    uint32_t height;
    uint32_t source_stride;
    uint32_t row_bytes;
    uint32_t format;
    uint32_t x0;
    uint32_t y0;
    uint32_t x1;
    uint32_t y1;
    int64_t clipped_x0;
    int64_t clipped_y0;
    int64_t clipped_x1;
    int64_t clipped_y1;

    if (!surface || surface_bytes_per_pixel(surface) != RK_WEB_BYTES_PER_PIXEL) {
        return;
    }

    width = surface_width(surface);
    height = surface_height(surface);
    source_stride = surface_stride(surface);
    format = surface_format(surface);
    if (width == 0 || height == 0 || width > RK_WEB_MAX_WIDTH ||
        height > RK_WEB_MAX_HEIGHT) {
        return;
    }

    row_bytes = width * RK_WEB_BYTES_PER_PIXEL;
    if (atomic_load_explicit(&rk_web_frame_width,
                             memory_order_relaxed) != width ||
        atomic_load_explicit(&rk_web_frame_height,
                             memory_order_relaxed) != height ||
        atomic_load_explicit(&rk_web_frame_stride,
                             memory_order_relaxed) != row_bytes ||
        atomic_load_explicit(&rk_web_frame_format,
                             memory_order_relaxed) != format) {
        damage_x = 0;
        damage_y = 0;
        damage_width = width;
        damage_height = height;
    }

    if (damage_width <= 0 || damage_height <= 0) {
        return;
    }
    clipped_x0 = MAX((int64_t)damage_x, 0);
    clipped_y0 = MAX((int64_t)damage_y, 0);
    clipped_x1 = MIN((int64_t)damage_x + damage_width, width);
    clipped_y1 = MIN((int64_t)damage_y + damage_height, height);
    if (clipped_x0 >= clipped_x1 || clipped_y0 >= clipped_y1) {
        return;
    }
    x0 = clipped_x0;
    y0 = clipped_y0;
    x1 = clipped_x1;
    y1 = clipped_y1;

    for (uint32_t y = y0; y < y1; y++) {
        uint32_t *restrict destination =
            (uint32_t *)(rk_web_framebuffer + y * row_bytes) + x0;
        const uint32_t *restrict source =
            (const uint32_t *)((const uint8_t *)surface_data(surface) +
                               y * source_stride) + x0;
        uint32_t remaining = x1 - x0;

#ifdef __wasm_simd128__
        while (remaining >= 4) {
            v128_t pixels = wasm_v128_load(source);
            v128_t alpha = wasm_i8x16_splat(-1);
            v128_t rgba = wasm_i8x16_shuffle(
                pixels, alpha, 2, 1, 0, 16, 6, 5, 4, 16,
                10, 9, 8, 16, 14, 13, 12, 16);

            wasm_v128_store(destination, rgba);
            source += 4;
            destination += 4;
            remaining -= 4;
        }
#endif
        while (remaining-- != 0) {
            uint32_t pixel = *source++;

            /* QEMU's x8r8g8b8 bytes are BGRA; ImageData requires RGBA. */
            *destination++ = 0xff000000U | (pixel & 0x0000ff00U) |
                             ((pixel & 0x000000ffU) << 16) |
                             ((pixel & 0x00ff0000U) >> 16);
        }
    }

    atomic_store_explicit(&rk_web_frame_width, width, memory_order_relaxed);
    atomic_store_explicit(&rk_web_frame_height, height, memory_order_relaxed);
    atomic_store_explicit(&rk_web_frame_stride, row_bytes,
                          memory_order_relaxed);
    atomic_store_explicit(&rk_web_frame_format, format,
                          memory_order_relaxed);
    atomic_store_explicit(&rk_web_frame_damage_x, x0, memory_order_relaxed);
    atomic_store_explicit(&rk_web_frame_damage_y, y0, memory_order_relaxed);
    atomic_store_explicit(&rk_web_frame_damage_width, x1 - x0,
                          memory_order_relaxed);
    atomic_store_explicit(&rk_web_frame_damage_height, y1 - y0,
                          memory_order_relaxed);
    atomic_fetch_add_explicit(&rk_web_frame_generation, 1,
                              memory_order_release);
}

static void rk_web_refresh(DisplayChangeListener *dcl)
{
    atomic_fetch_or_explicit(&rk_web_bridge_state, 1U << 3,
                             memory_order_relaxed);
    qemu_console_hw_update(dcl->con);
}

static void rk_web_gfx_update(DisplayChangeListener *dcl,
                              int x, int y, int width, int height)
{
    atomic_fetch_or_explicit(&rk_web_bridge_state, 1U << 4,
                             memory_order_relaxed);
    rk_web_copy_surface(dcl, x, y, width, height);
}

static void rk_web_gfx_switch(DisplayChangeListener *dcl,
                              DisplaySurface *new_surface)
{
    atomic_fetch_or_explicit(&rk_web_bridge_state, 1U << 4,
                             memory_order_relaxed);
    rk_web_copy_surface(dcl, 0, 0, INT_MAX, INT_MAX);
}

static const DisplayChangeListenerOps rk_web_display_ops = {
    .dpy_name = "rkernel-web",
    .dpy_refresh = rk_web_refresh,
    .dpy_gfx_update = rk_web_gfx_update,
    .dpy_gfx_switch = rk_web_gfx_switch,
};

static void rk_web_machine_ready(Notifier *notifier, void *opaque)
{
    QemuConsole *console = qemu_console_lookup_by_index(0);

    atomic_fetch_or_explicit(&rk_web_bridge_state, 1U,
                             memory_order_relaxed);
    rk_web_request_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                        rk_web_request_tick, NULL);
    timer_mod(rk_web_request_timer,
              qemu_clock_get_ms(QEMU_CLOCK_REALTIME));
    if (!console || !qemu_console_is_graphic(console)) {
        warn_report("rKernel web bridge could not find graphical console 0");
        return;
    }
    atomic_fetch_or_explicit(&rk_web_bridge_state, 1U << 1,
                             memory_order_relaxed);

    qemu_console_register_listener(console, &rk_web_dcl,
                                   &rk_web_display_ops);
    qemu_console_listener_set_refresh(&rk_web_dcl,
                                      GUI_REFRESH_INTERVAL_DEFAULT);
    atomic_fetch_or_explicit(&rk_web_bridge_state, 1U << 2,
                             memory_order_release);
}

static Notifier rk_web_machine_ready_notifier = {
    .notify = rk_web_machine_ready,
};

static void rk_web_register(void)
{
    qemu_add_machine_init_done_notifier(&rk_web_machine_ready_notifier);
}

type_init(rk_web_register)

RK_WEB_EXPORT uintptr_t rk_web_frame_data(void)
{
    return (uintptr_t)rk_web_framebuffer;
}

RK_WEB_EXPORT uint32_t rk_web_frame_generation_get(void)
{
    return atomic_load_explicit(&rk_web_frame_generation,
                                memory_order_acquire);
}

RK_WEB_EXPORT uint32_t rk_web_frame_width_get(void)
{
    return atomic_load_explicit(&rk_web_frame_width, memory_order_relaxed);
}

RK_WEB_EXPORT uint32_t rk_web_frame_height_get(void)
{
    return atomic_load_explicit(&rk_web_frame_height, memory_order_relaxed);
}

RK_WEB_EXPORT uint32_t rk_web_frame_stride_get(void)
{
    return atomic_load_explicit(&rk_web_frame_stride, memory_order_relaxed);
}

RK_WEB_EXPORT uint32_t rk_web_frame_format_get(void)
{
    return atomic_load_explicit(&rk_web_frame_format, memory_order_relaxed);
}

RK_WEB_EXPORT uint32_t rk_web_bridge_state_get(void)
{
    return atomic_load_explicit(&rk_web_bridge_state,
                                memory_order_acquire);
}

RK_WEB_EXPORT uintptr_t rk_web_frame_generation_address(void)
{
    return (uintptr_t)&rk_web_frame_generation;
}

RK_WEB_EXPORT uintptr_t rk_web_frame_width_address(void)
{
    return (uintptr_t)&rk_web_frame_width;
}

RK_WEB_EXPORT uintptr_t rk_web_frame_height_address(void)
{
    return (uintptr_t)&rk_web_frame_height;
}

RK_WEB_EXPORT uintptr_t rk_web_frame_stride_address(void)
{
    return (uintptr_t)&rk_web_frame_stride;
}

RK_WEB_EXPORT uintptr_t rk_web_frame_format_address(void)
{
    return (uintptr_t)&rk_web_frame_format;
}

RK_WEB_EXPORT uintptr_t rk_web_frame_damage_x_address(void)
{
    return (uintptr_t)&rk_web_frame_damage_x;
}

RK_WEB_EXPORT uintptr_t rk_web_frame_damage_y_address(void)
{
    return (uintptr_t)&rk_web_frame_damage_y;
}

RK_WEB_EXPORT uintptr_t rk_web_frame_damage_width_address(void)
{
    return (uintptr_t)&rk_web_frame_damage_width;
}

RK_WEB_EXPORT uintptr_t rk_web_frame_damage_height_address(void)
{
    return (uintptr_t)&rk_web_frame_damage_height;
}

RK_WEB_EXPORT uintptr_t rk_web_bridge_state_address(void)
{
    return (uintptr_t)&rk_web_bridge_state;
}

RK_WEB_EXPORT uintptr_t rk_web_interaction_generation_address(void)
{
    return (uintptr_t)&rk_web_interaction_generation;
}

RK_WEB_EXPORT uint32_t rk_web_interaction_generation_get(void)
{
    return atomic_load_explicit(&rk_web_interaction_generation,
                                memory_order_acquire);
}

RK_WEB_EXPORT uint32_t rk_web_input_pending_get(void)
{
    uint32_t input_head = atomic_load_explicit(&rk_web_input_head,
                                                memory_order_acquire);
    uint32_t input_tail = atomic_load_explicit(&rk_web_input_tail,
                                                memory_order_acquire);
    uint32_t serial_head = atomic_load_explicit(&rk_web_serial_input_head,
                                                 memory_order_acquire);
    uint32_t serial_tail = atomic_load_explicit(&rk_web_serial_input_tail,
                                                 memory_order_acquire);

    return input_head != input_tail || serial_head != serial_tail;
}

RK_WEB_EXPORT uintptr_t rk_web_input_address(void)
{
    return (uintptr_t)rk_web_input;
}

RK_WEB_EXPORT uintptr_t rk_web_input_head_address(void)
{
    return (uintptr_t)&rk_web_input_head;
}

RK_WEB_EXPORT uintptr_t rk_web_input_tail_address(void)
{
    return (uintptr_t)&rk_web_input_tail;
}

RK_WEB_EXPORT uintptr_t rk_web_reset_requested_address(void)
{
    return (uintptr_t)&rk_web_reset_requested;
}

RK_WEB_EXPORT uintptr_t rk_web_serial_input_address(void)
{
    return (uintptr_t)rk_web_serial_input;
}

RK_WEB_EXPORT uintptr_t rk_web_serial_input_head_address(void)
{
    return (uintptr_t)&rk_web_serial_input_head;
}

RK_WEB_EXPORT uintptr_t rk_web_serial_input_tail_address(void)
{
    return (uintptr_t)&rk_web_serial_input_tail;
}

RK_WEB_EXPORT uintptr_t rk_web_serial_irq_retriggers_address(void)
{
    return (uintptr_t)&rk_web_serial_irq_retriggers;
}

RK_WEB_EXPORT int rk_web_key_event(uint32_t linux_keycode, int down)
{
    uint32_t head = atomic_load_explicit(&rk_web_input_head,
                                         memory_order_relaxed);
    uint32_t next = (head + 1) % RK_WEB_INPUT_CAPACITY;
    uint32_t tail = atomic_load_explicit(&rk_web_input_tail,
                                         memory_order_acquire);

    if (next == tail || linux_keycode > UINT16_MAX) {
        return 0;
    }

    rk_web_input[head] = (RkWebKeyEvent) {
        .linux_keycode = linux_keycode,
        .down = down != 0,
    };
    atomic_store_explicit(&rk_web_input_head, next, memory_order_release);
    return 1;
}

RK_WEB_EXPORT void rk_web_reset(void)
{
    atomic_store_explicit(&rk_web_reset_requested, 1,
                          memory_order_release);
}
