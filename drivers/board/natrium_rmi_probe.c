/* Included by drivers.c: opt-in polling for natrium's Synaptics TD4722B7. */
#include <kern/thread.h>
#include <os/atomic_private.h>

#include "kernel.h"
#include "mmio.h"

static vm_offset_t natrium_rmi_tlmm;
static uint64_t natrium_rmi_cursor;

uint64_t hakios_natrium_touch_cursor(void);

uint64_t
hakios_natrium_touch_cursor(void)
{
	return os_atomic_load(&natrium_rmi_cursor, relaxed);
}
#define HAKIOS_TLMM natrium_rmi_tlmm
#include "tlmm.h"
#include "i2c_gpio.h"

enum {
	NAT_RMI_ADDR = 0x20,
	NAT_RMI_SDA = 87,
	NAT_RMI_SCL = 88,
	NAT_RMI_RESET = 89,
	NAT_RMI_IRQ = 125,
	NAT_RMI_PAGE = 0xff,
	NAT_RMI_PDT_TOP = 0xe9,
	NAT_RMI_PDT_END = 0x05,
	NAT_RMI_PDT_ENTRY = 6,
	NAT_RMI_F01_SLEEP_MASK = 0x03,
	NAT_RMI_F01_NO_SLEEP = 0x04,
	NAT_RMI_F01_FLASH_PROG = 0x40,
	NAT_RMI_F01_CONFIGURED = 0x80,
	NAT_RMI_F12_REPORT_ALL = 0xff,
	NAT_RMI_F12_REPORT_BYTES = 8,
	NAT_RMI_F12_FINGER = 1,
	NAT_RMI_F12_GLOVED_FINGER = 6,
	NAT_RMI_F12_MAX_OBJECTS = 10,
	NAT_RMI_POLL_MS = 25,
};

struct nat_rmi_function {
	uint8_t query, control, data;
};

static struct nat_rmi_touch {
	unsigned f01_data, report, slots, max_x, max_y;
} nat_rmi_touch;

struct nat_rmi_contact {
	unsigned x, y;
	bool down;
};

static bool
nat_rmi_select_page(struct i2c_gpio *bus, uint8_t page)
{
	i2c_gpio_start(bus);
	bool ok = i2c_gpio_write(bus, NAT_RMI_ADDR << 1) && i2c_gpio_write(bus, NAT_RMI_PAGE) &&
	    i2c_gpio_write(bus, page);
	i2c_gpio_stop(bus);
	return ok;
}

static bool
nat_rmi_read(struct i2c_gpio *bus, unsigned reg, uint8_t *bytes, unsigned count)
{
	if (reg >= NAT_RMI_PAGE || !count || count > NAT_RMI_PAGE - reg) {
		return false;
	}
	i2c_gpio_start(bus);
	bool ok = i2c_gpio_write(bus, NAT_RMI_ADDR << 1) && i2c_gpio_write(bus, reg);
	if (ok) {
		i2c_gpio_start(bus);
		ok = i2c_gpio_write(bus, (NAT_RMI_ADDR << 1) | 1);
	}
	if (ok) {
		for (unsigned i = 0; i < count; i++) {
			bytes[i] = i2c_gpio_read(bus, i + 1 < count);
		}
	}
	i2c_gpio_stop(bus);
	return ok;
}

static bool
nat_rmi_write(struct i2c_gpio *bus, unsigned reg, uint8_t value)
{
	if (reg >= NAT_RMI_PAGE) {
		return false;
	}
	i2c_gpio_start(bus);
	bool ok = i2c_gpio_write(bus, NAT_RMI_ADDR << 1) && i2c_gpio_write(bus, reg) &&
	    i2c_gpio_write(bus, value);
	i2c_gpio_stop(bus);
	return ok;
}

static unsigned
nat_rmi_le16(const uint8_t *bytes)
{
	return bytes[0] | ((unsigned)bytes[1] << 8);
}

static unsigned
nat_rmi_control_offset(uint32_t present, unsigned control)
{
	return __builtin_popcount(present & ((1u << control) - 1));
}

static bool
nat_rmi_configure(struct i2c_gpio *bus, struct nat_rmi_function f01, struct nat_rmi_function f12)
{
	uint8_t status[2];
	uint8_t query5_size, query8_size, query5[5], query8[2];
	if (!nat_rmi_read(bus, f01.data, status, sizeof(status)) || (status[0] & NAT_RMI_F01_FLASH_PROG) ||
	    !nat_rmi_read(bus, f12.query + 4, &query5_size, 1) || query5_size < sizeof(query5) ||
	    !nat_rmi_read(bus, f12.query + 5, query5, sizeof(query5)) ||
	    !nat_rmi_read(bus, f12.query + 7, &query8_size, 1) || query8_size < sizeof(query8) ||
	    !nat_rmi_read(bus, f12.query + 8, query8, sizeof(query8))) {
		printf("natrium rmi: F12 queries unavailable or controller in flash mode\n");
		return false;
	}
	/* Query 5 holds control presence bits after the size of Query 6. */
	uint32_t controls = nat_rmi_le16(query5 + 1) | ((uint32_t)nat_rmi_le16(query5 + 3) << 16);
	unsigned dimensions_control = (controls & (1u << 8)) ? 8 : 31;
	uint32_t required = (1u << 23) | (1u << 28) | (1u << dimensions_control);
	if ((controls & required) != required || !(query8[1] & 2)) {
		printf("natrium rmi: F12 controls=%08x data=%02x are missing required registers\n", controls, query8[1]);
		return false;
	}
	unsigned ctrl23 = f12.control + nat_rmi_control_offset(controls, 23);
	unsigned ctrl28 = f12.control + nat_rmi_control_offset(controls, 28);
	unsigned ctrl_dimensions = f12.control + nat_rmi_control_offset(controls, dimensions_control);
	uint8_t objects[2], dimensions[4], device_ctrl;
	if (!nat_rmi_read(bus, ctrl23, objects, sizeof(objects)) ||
	    !nat_rmi_read(bus, ctrl_dimensions, dimensions, sizeof(dimensions)) ||
	    !nat_rmi_read(bus, f01.control, &device_ctrl, 1)) {
		printf("natrium rmi: F12 control read failed\n");
		return false;
	}
	struct nat_rmi_touch layout = {
		.f01_data = f01.data,
		.report = f12.data + (query8[1] & 1u),
		.slots = objects[1] < NAT_RMI_F12_MAX_OBJECTS ? objects[1] : NAT_RMI_F12_MAX_OBJECTS,
		.max_x = nat_rmi_le16(dimensions), .max_y = nat_rmi_le16(dimensions + 2),
	};
	if (!layout.max_x || !layout.max_y || layout.max_x == UINT16_MAX || layout.max_y == UINT16_MAX ||
	    !layout.slots || layout.report + layout.slots * NAT_RMI_F12_REPORT_BYTES > NAT_RMI_PAGE) {
		printf("natrium rmi: F12 invalid layout max=%ux%u slots=%u report=%02x\n",
		    layout.max_x, layout.max_y, layout.slots, layout.report);
		return false;
	}
	/* Match the TD4722B7's native Android report fields. These controls are volatile. */
	device_ctrl &= ~NAT_RMI_F01_SLEEP_MASK;
	device_ctrl |= NAT_RMI_F01_CONFIGURED | NAT_RMI_F01_NO_SLEEP;
	if (!nat_rmi_write(bus, ctrl28, NAT_RMI_F12_REPORT_ALL) || !nat_rmi_write(bus, f01.control, device_ctrl)) {
		printf("natrium rmi: could not enable F12 reports\n");
		return false;
	}
	nat_rmi_touch = layout;
	printf("natrium rmi: F12 layout report=%02x ctrl28=%02x max=%ux%u slots=%u status=%02x\n",
	    layout.report, ctrl28, layout.max_x, layout.max_y, layout.slots, status[0]);
	return true;
}

static void
nat_rmi_post_frame(const struct nat_rmi_touch *layout, struct nat_rmi_contact *contacts, const uint8_t *frame)
{
	for (unsigned slot = 0; slot < layout->slots; slot++, frame += NAT_RMI_F12_REPORT_BYTES) {
		struct nat_rmi_contact *last = &contacts[slot];
		bool down = frame[0] == NAT_RMI_F12_FINGER || frame[0] == NAT_RMI_F12_GLOVED_FINGER;
		if (!down) {
			if (last->down) {
				hakios_touch_post(HAKIOS_TOUCH_UP, slot, last->x, last->y);
				last->down = false;
				if (slot == 0) {
					os_atomic_store(&natrium_rmi_cursor, (1ull << 63) | ((uint64_t)last->y << 16) | last->x, relaxed);
				}
			}
			continue;
		}
		unsigned raw_x = nat_rmi_le16(frame + 1), raw_y = nat_rmi_le16(frame + 3);
		unsigned x = (raw_x <= layout->max_x ? raw_x : layout->max_x) * 65535u / layout->max_x;
		unsigned y = (raw_y <= layout->max_y ? raw_y : layout->max_y) * 65535u / layout->max_y;
		if (!last->down || x != last->x || y != last->y) {
			hakios_touch_post(last->down ? HAKIOS_TOUCH_MOVE : HAKIOS_TOUCH_DOWN, slot, x, y);
			*last = (struct nat_rmi_contact){ .x = x, .y = y, .down = true };
			if (slot == 0) {
				os_atomic_store(&natrium_rmi_cursor, (3ull << 62) | ((uint64_t)y << 16) | x, relaxed);
			}
		}
	}
}

static void
nat_rmi_poll(void *unused, wait_result_t result)
{
	(void)unused;
	(void)result;
	const struct nat_rmi_touch *layout = &nat_rmi_touch;
	struct nat_rmi_contact contacts[NAT_RMI_F12_MAX_OBJECTS] = { 0 };
	struct i2c_gpio bus = { .sda = NAT_RMI_SDA, .scl = NAT_RMI_SCL };
	unsigned failures = 0;
	bool first_frame = true;
	for (;;) {
		uint8_t status[2];
		uint8_t frame[NAT_RMI_F12_MAX_OBJECTS * NAT_RMI_F12_REPORT_BYTES] = { 0 };
		bool read = false;
		if (i2c_gpio_take(&bus)) {
			/* Read F01 interrupt status to clear attention before sampling the current frame. */
			read = nat_rmi_read(&bus, layout->f01_data, status, sizeof(status)) &&
			    nat_rmi_read(&bus, layout->report, frame, layout->slots * NAT_RMI_F12_REPORT_BYTES);
			i2c_gpio_give_back(&bus);
		}
		if (read) {
			if (first_frame) {
				printf("natrium rmi: F12 polling active status=%02x attention=%02x object0=%02x\n",
				    status[0], status[1], frame[0]);
				first_frame = false;
			}
			failures = 0;
			nat_rmi_post_frame(layout, contacts, frame);
		} else if (failures < 8 && ++failures == 8) {
			printf("natrium rmi: F12 report reads interrupted\n");
			memset(frame, 0, sizeof(frame));
			nat_rmi_post_frame(layout, contacts, frame);
		}
		IOSleep(NAT_RMI_POLL_MS);
	}
}

static void
natrium_rmi_probe(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t enabled = 0;
	if (!board || strcmp(board->name, "natrium") != 0 || !board->pins.tlmm ||
	    !PE_parse_boot_argn("natrium_rmi", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
	/* ml_io_map installs a permanent kernel mapping. */
	natrium_rmi_tlmm = ml_io_map(board->pins.tlmm, TLMM_SIZE);
	if (!natrium_rmi_tlmm) {
		printf("natrium rmi: TLMM mapping failed\n");
		return;
	}
	printf("natrium rmi: I2C SDA GPIO%u, SCL GPIO%u, reset=%u irq=%u\n",
	    NAT_RMI_SDA, NAT_RMI_SCL, gpio_get(NAT_RMI_RESET), gpio_get(NAT_RMI_IRQ));
	struct i2c_gpio bus = { .sda = NAT_RMI_SDA, .scl = NAT_RMI_SCL };
	if (!i2c_gpio_take(&bus)) {
		printf("natrium rmi: I2C bus not idle\n");
		return;
	}
	if (!nat_rmi_select_page(&bus, 0)) {
		printf("natrium rmi: controller did not acknowledge page 0\n");
		i2c_gpio_give_back(&bus);
		return;
	}
	struct nat_rmi_function f01 = { 0 }, f12 = { 0 };
	for (int reg = NAT_RMI_PDT_TOP; reg >= NAT_RMI_PDT_END; reg -= NAT_RMI_PDT_ENTRY) {
		uint8_t fn[NAT_RMI_PDT_ENTRY];
		if (!nat_rmi_read(&bus, (uint8_t)reg, fn, sizeof(fn))) {
			printf("natrium rmi: descriptor read failed at %02x\n", reg);
			break;
		}
		if (!fn[5]) {
			break;
		}
		printf("natrium rmi: F%02x query=%02x command=%02x control=%02x data=%02x irq=%02x\n",
		    fn[5], fn[0], fn[1], fn[2], fn[3], fn[4]);
		if (fn[5] == 1) {
			f01 = (struct nat_rmi_function){ fn[0], fn[2], fn[3] };
		} else if (fn[5] == 0x12) {
			f12 = (struct nat_rmi_function){ fn[0], fn[2], fn[3] };
		}
	}
	uint8_t id[11];
	bool configured = false;
	if (f01.query && f12.query && nat_rmi_read(&bus, f01.query + 11, id, 10)) {
		for (unsigned i = 0; i < 10; i++) {
			if (id[i] < 0x20 || id[i] > 0x7e) {
				id[i] = '.';
			}
		}
		id[10] = 0;
		printf("natrium rmi: controller identified: %s, touch F12\n", id);
		if (memcmp(id, "TD4722B7", 8) == 0) {
			configured = nat_rmi_configure(&bus, f01, f12);
		}
	} else {
		printf("natrium rmi: no complete controller identification\n");
	}
	i2c_gpio_give_back(&bus);
	if (configured) {
		thread_t thread;
		if (kernel_thread_start(nat_rmi_poll, NULL, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		} else {
			printf("natrium rmi: could not start F12 polling thread\n");
		}
	}
}
