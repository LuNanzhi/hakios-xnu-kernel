/* Refresh the Qualcomm firmware's RGB888 splash from XNU's 32-bit video console. */
#include <console/video_console.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

#include "board.h"
#include "kernel.h"
#include "log.h"

#define NATRIUM_WIDTH             1080u
#define NATRIUM_HEIGHT            1920u
#define NATRIUM_CONSOLE_PA        0x84000000u
#define NATRIUM_SPLASH_PAGE_PA    0x83400000u
#define NATRIUM_SPLASH_OFFSET     0x1000u
#define NATRIUM_SPLASH_SIZE       (NATRIUM_WIDTH * NATRIUM_HEIGHT * 3u)
#define NATRIUM_SPLASH_PA         (NATRIUM_SPLASH_PAGE_PA + NATRIUM_SPLASH_OFFSET)
#define NATRIUM_MDP_WINDOW_PA    0x00900000u
#define NATRIUM_MMCC_PA           0x008c0000u
#define NATRIUM_DSI0_PA           0x00994000u
#define NATRIUM_GCC_PAGE_PA       0x00308000u
#define NATRIUM_REFRESH_MS        50u

extern struct vc_info vinfo;
extern uint64_t hakios_natrium_touch_cursor(void);
void hakios_natrium_console_init(void);

static bool
natrium_mdp_ready(const volatile uint32_t *mmcc, const volatile uint32_t *mdp, const volatile uint32_t *dsi)
{
	/* The clock gates must be reachable before reading either controller. */
	if (!(mmcc[0x2304 / 4] & (1u << 31)) ||
	    ((mmcc[0x2308 / 4] | mmcc[0x231c / 4]) & (1u << 31))) {
		return false;
	}

	/* The route and VIG0 source observed on natrium after fastboot boot. */
	return (mdp[0x1000 / 4] >> 16) == 0x1007 &&
	       (mdp[0x1004 / 4] & 0xff00) == 0x0100 &&
	       mdp[0x12f4 / 4] == 0 &&
	       (mdp[0x2014 / 4] & 0x3a007f) == 0x20020 &&
	       mdp[0x2000 / 4] == 1 &&
	       mdp[0x5004 / 4] == (NATRIUM_HEIGHT << 16 | NATRIUM_WIDTH) &&
	       mdp[0x5008 / 4] == 0 &&
	       mdp[0x5014 / 4] == NATRIUM_SPLASH_PA &&
	       mdp[0x5024 / 4] == NATRIUM_WIDTH * 3u &&
	       mdp[0x5030 / 4] == 0x2243f &&
	       !(mdp[0x5038 / 4] & 1u) &&
	       (dsi[0x004 / 4] & 7u) == 5;
}

static void
natrium_present(const volatile uint32_t *src, volatile uint32_t *dst, unsigned first_row,
    unsigned last_row, uint64_t cursor)
{
	int cursor_x = (cursor & 0xffffu) * (NATRIUM_WIDTH - 1) / 65535u;
	int cursor_y = ((cursor >> 16) & 0xffffu) * (NATRIUM_HEIGHT - 1) / 65535u;
	uint32_t color = (cursor & (1ull << 62)) ? 0x00ff40 : 0xffb000;
	/* Pack four little-endian XRGB pixels into three aligned stores. */
	unsigned first_pixel = first_row * NATRIUM_WIDTH;
	src += first_pixel;
	dst += first_pixel * 3u / 4u;
	for (unsigned int i = first_pixel; i < NATRIUM_WIDTH * last_row; i += 4) {
		uint32_t p0 = *src++ & 0xffffff;
		uint32_t p1 = *src++ & 0xffffff;
		uint32_t p2 = *src++ & 0xffffff;
		uint32_t p3 = *src++ & 0xffffff;
		int y = i / NATRIUM_WIDTH;
		if ((cursor & (1ull << 63)) && y >= cursor_y - 20 && y <= cursor_y + 20) {
			uint32_t pixels[4] = { p0, p1, p2, p3 };
			for (unsigned j = 0; j < 4; j++) {
				int dx = (int)((i + j) % NATRIUM_WIDTH) - cursor_x;
				int dy = y - cursor_y;
				if ((dx >= -20 && dx <= 20 && dy >= -2 && dy <= 2) ||
				    (dy >= -20 && dy <= 20 && dx >= -2 && dx <= 2)) {
					pixels[j] = color;
				}
			}
			p0 = pixels[0];
			p1 = pixels[1];
			p2 = pixels[2];
			p3 = pixels[3];
		}

		*dst++ = p0 | (p1 << 24);
		*dst++ = (p1 >> 8) | (p2 << 16);
		*dst++ = (p2 >> 16) | (p3 << 8);
	}
}

static void
natrium_present_cursor_rows(const volatile uint32_t *src, volatile uint32_t *dst,
    uint64_t old_cursor, uint64_t cursor)
{
	unsigned y = ((old_cursor >> 16) & 0xffffu) * (NATRIUM_HEIGHT - 1) / 65535u;
	unsigned first = y > 20 ? y - 20 : 0;
	unsigned last = y + 21 < NATRIUM_HEIGHT ? y + 21 : NATRIUM_HEIGHT;
	natrium_present(src, dst, first, last, cursor);
}

static void
natrium_console_thread(__unused void *argument, __unused wait_result_t result)
{
	const volatile uint32_t *gcc = (const volatile uint32_t *)ml_io_map(NATRIUM_GCC_PAGE_PA, 0x4000);
	const volatile uint32_t *mmcc = (const volatile uint32_t *)ml_io_map(NATRIUM_MMCC_PA, 0x4000);
	volatile uint32_t *mdp = (volatile uint32_t *)ml_io_map(NATRIUM_MDP_WINDOW_PA, 0x8000);
	const volatile uint32_t *dsi = (const volatile uint32_t *)ml_io_map(NATRIUM_DSI0_PA, 0x4000);
	vm_offset_t splash_page = ml_io_map_wcomb(NATRIUM_SPLASH_PAGE_PA, NATRIUM_SPLASH_OFFSET + NATRIUM_SPLASH_SIZE);
	bool presented = false;
	unsigned frames = 0;
	unsigned partial_frames = 0;
	uint64_t previous_cursor = 0;

	if (gcc && mmcc && mdp && dsi && splash_page && (gcc[0x1008 / 4] & 1u) &&
	    natrium_mdp_ready(mmcc, mdp, dsi)) {
		volatile uint32_t *splash = (volatile uint32_t *)(splash_page + NATRIUM_SPLASH_OFFSET);

		hakios_say("natrium console: firmware DSI0 command route ready\n");
		while ((gcc[0x1008 / 4] & 1u) && natrium_mdp_ready(mmcc, mdp, dsi)) {
			if (dsi[0x008 / 4] == 0) {
				uint64_t cursor = hakios_natrium_touch_cursor();
				const volatile uint32_t *src = (const volatile uint32_t *)vinfo.v_baseaddr;
				/* A released contact may coincide with console output or scrolling. */
				if ((cursor & (1ull << 62)) && frames % 40 != 0) {
					if (previous_cursor & (1ull << 63)) {
						natrium_present_cursor_rows(src, splash, previous_cursor, cursor);
					}
					natrium_present_cursor_rows(src, splash, cursor, cursor);
					partial_frames++;
				} else {
					natrium_present(src, splash, 0, NATRIUM_HEIGHT, cursor);
				}
				previous_cursor = cursor;
				__asm__ volatile("dsb sy" ::: "memory");
				mdp[0x201c / 4] = 1;
				if (++frames % 100 == 0) {
					printf("natrium console: frames=%u partial=%u refresh_ms=%u\n",
					    frames, partial_frames, NATRIUM_REFRESH_MS);
				}
				if (!presented) {
					hakios_say("natrium console: submitted first frame\n");
					presented = true;
				}
			}
			assert_wait_timeout((event_t)&vinfo, THREAD_UNINT, NATRIUM_REFRESH_MS, NSEC_PER_MSEC);
			thread_block(THREAD_CONTINUE_NULL);
		}
	}
	hakios_say("natrium console: firmware display route unavailable\n");
	thread_terminate(current_thread());
}

void
hakios_natrium_console_init(void)
{
	uint32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("natrium_console", &enabled, sizeof(enabled)) || !enabled ||
	    strcmp(hakios_board()->name, "natrium") != 0) {
		return;
	}
	if (!vinfo.v_baseaddr || (vinfo.v_physaddr && vinfo.v_physaddr != NATRIUM_CONSOLE_PA) ||
	    vinfo.v_width != NATRIUM_WIDTH || vinfo.v_height != NATRIUM_HEIGHT ||
	    vinfo.v_depth != 32 || vinfo.v_rowbytes != NATRIUM_WIDTH * 4u) {
		hakios_say("natrium console: XNU video buffer does not match the loader handoff\n");
		return;
	}
	if (kernel_thread_start(natrium_console_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_set_thread_name(thread, "natrium console");
		thread_deallocate(thread);
	}
}
