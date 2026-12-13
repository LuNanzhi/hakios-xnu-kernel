/* Included by drivers.c: opt-in identification of natrium's Synaptics RMI4 touch controller. */
#include "kernel.h"
#include "mmio.h"

static vm_offset_t natrium_rmi_tlmm;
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
nat_rmi_read(struct i2c_gpio *bus, uint8_t reg, uint8_t *bytes, unsigned count)
{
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

static void
natrium_rmi_probe(void)
{
	const struct hakios_board *board = hakios_board();
	uint32_t enabled = 0;
	if (!board || strcmp(board->name, "natrium") != 0 || !board->pins.tlmm ||
	    !PE_parse_boot_argn("natrium_rmi", &enabled, sizeof(enabled)) || enabled != 1) {
		return;
	}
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
		ml_io_unmap(natrium_rmi_tlmm, TLMM_SIZE);
		return;
	}
	if (!nat_rmi_select_page(&bus, 0)) {
		printf("natrium rmi: controller did not acknowledge page 0\n");
		i2c_gpio_give_back(&bus);
		ml_io_unmap(natrium_rmi_tlmm, TLMM_SIZE);
		return;
	}
	unsigned f01 = 0, touch = 0;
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
			f01 = fn[0];
		} else if (fn[5] == 0x11 || fn[5] == 0x12) {
			touch = fn[5];
		}
	}
	uint8_t id[11];
	if (f01 && f01 + 21 <= NAT_RMI_PAGE && touch && nat_rmi_read(&bus, (uint8_t)(f01 + 11), id, 10)) {
		for (unsigned i = 0; i < 10; i++) {
			if (id[i] < 0x20 || id[i] > 0x7e) {
				id[i] = '.';
			}
		}
		id[10] = 0;
		printf("natrium rmi: controller identified: %s, touch F%02x\n", id, touch);
	} else {
		printf("natrium rmi: no complete controller identification\n");
	}
	i2c_gpio_give_back(&bus);
	ml_io_unmap(natrium_rmi_tlmm, TLMM_SIZE);
}
