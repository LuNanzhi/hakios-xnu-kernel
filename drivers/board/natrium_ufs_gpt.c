/* Included by ufs.c. Read-only access to natrium's boot and recovery partitions. */
#include "cache.h"
#include "mmio.h"
#include <pexpert/device_tree.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

enum {
	NAT_UFS_CAP = 0x00, NAT_UFS_VER = 0x08, NAT_UFS_IS = 0x20,
	NAT_UFS_HCS = 0x30, NAT_UFS_HCE = 0x34, NAT_UFS_BASE = 0x50,
	NAT_UFS_BASE_HI = 0x54, NAT_UFS_DOOR = 0x58, NAT_UFS_CLEAR = 0x5c, NAT_UFS_RUN = 0x60,
	NAT_UFS_BLOCK = 4096, NAT_UFS_RESPONSE = 512, NAT_UFS_PRD = 1024,
	NAT_UFS_APFS_MINOR = 2, NAT_UFS_APFS_EXTENTS = 128, NAT_UFS_TRANSFER_BLOCKS = 64,
};

static const struct {
	uint8_t lun, blocks;
	const char *node;
} nat_ufs_samples[] = {
	{ 0, 2, "natrium-gpt0" },
	{ 4, 3, "natrium-gpt4" },
};

static struct {
	uint8_t lun, gpt_blocks;
	const char *gpt_name, *node;
	uint32_t first, blocks, block_size;
} nat_ufs_partitions[] = {
	{ 0, 2, "recovery", "natrium-recovery", 0, 0, NAT_UFS_BLOCK },
	{ 4, 3, "boot", "natrium-boot", 0, 0, NAT_UFS_BLOCK },
	{ 0, 2, "userdata", "natrium-apfs", 0, 0, NAT_UFS_BLOCK },
};

struct nat_ufs_apfs_map {
	char magic[8];
	uint32_t count, blocks;
	struct { uint32_t start, blocks; } extents[NAT_UFS_APFS_EXTENTS];
};
static struct nat_ufs_apfs_map nat_apfs_map;

struct nat_ufs_dma {
	uint32_t list[32][8];
	uint8_t upiu[NAT_UFS_PRD];
	uint32_t prd[4];
	uint8_t data[NAT_UFS_TRANSFER_BLOCKS * NAT_UFS_BLOCK] __attribute__((aligned(NAT_UFS_BLOCK)));
};

static LCK_GRP_DECLARE(nat_ufs_group, "natrium-ufs-gpt");
static LCK_MTX_DECLARE(nat_ufs_lock, &nat_ufs_group);
static vm_offset_t nat_ufs_mmio;
static struct nat_ufs_dma *nat_ufs_dma;
static uint64_t nat_ufs_pa;
static bool nat_ufs_failed;

static bool
nat_ufs_idle(void)
{
	uint64_t start = mach_absolute_time(), ns;
	do {
		if (rd(nat_ufs_mmio + NAT_UFS_DOOR) == 0) {
			return true;
		}
		absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
	} while (ns < 500000000);
	return false;
}

static int
nat_ufs_transfer(uint8_t lun, uint32_t lba, uint8_t blocks)
{
	vm_offset_t regs = nat_ufs_mmio;
	uint32_t old_lo = rd(regs + NAT_UFS_BASE), old_hi = rd(regs + NAT_UFS_BASE_HI);
	uint32_t size = (uint32_t)blocks * NAT_UFS_BLOCK;
	struct nat_ufs_dma *dma = nat_ufs_dma;
	uint8_t *response = dma->upiu + NAT_UFS_RESPONSE;

	if (nat_ufs_failed || (lun != 0 && lun != 4) || !blocks || blocks > sizeof(dma->data) / NAT_UFS_BLOCK ||
	    rd(regs + NAT_UFS_CAP) != 0x0107001f || rd(regs + NAT_UFS_VER) != 0x00010100 ||
	    (rd(regs + NAT_UFS_HCE) & 1) == 0 || (rd(regs + NAT_UFS_HCS) & 3) != 3 ||
	    rd(regs + NAT_UFS_RUN) != 1 || rd(regs + NAT_UFS_DOOR) || (rd(regs + NAT_UFS_IS) & 1) ||
	    old_hi || !old_lo || (old_lo & 1023) || old_lo == nat_ufs_pa) {
		return EBUSY;
	}
	bzero(dma, offsetof(struct nat_ufs_dma, data));
	dma->upiu[0] = 0x01;
	dma->upiu[1] = 0x40;
	dma->upiu[2] = lun;
	dma->upiu[13] = (uint8_t)(size >> 16);
	dma->upiu[14] = (uint8_t)(size >> 8);
	dma->upiu[16] = 0x28;                 /* READ(10) */
	dma->upiu[18] = (uint8_t)(lba >> 24);
	dma->upiu[19] = (uint8_t)(lba >> 16);
	dma->upiu[20] = (uint8_t)(lba >> 8);
	dma->upiu[21] = (uint8_t)lba;
	dma->upiu[24] = blocks;
	dma->prd[0] = (uint32_t)(nat_ufs_pa + offsetof(struct nat_ufs_dma, data));
	dma->prd[3] = size - 1;
	dma->list[0][0] = 1u << 26;            /* SCSI device-to-host only */
	dma->list[0][2] = 0x0f;
	dma->list[0][4] = (uint32_t)(nat_ufs_pa + offsetof(struct nat_ufs_dma, upiu));
	dma->list[0][6] = ((NAT_UFS_RESPONSE / 4) << 16) | (NAT_UFS_RESPONSE / 4);
	dma->list[0][7] = ((NAT_UFS_PRD / 4) << 16) | 1;
	hakios_cache_flush((uintptr_t)dma, (uintptr_t)dma->data + size);

	wr(regs + NAT_UFS_RUN, 0);
	if (rd(regs + NAT_UFS_RUN) != 0) {
		return EIO;
	}
	wr(regs + NAT_UFS_BASE, (uint32_t)nat_ufs_pa);
	wr(regs + NAT_UFS_BASE_HI, 0);
	wr(regs + NAT_UFS_RUN, 1);
	hakios_barrier();
	int error = 0;
	if (rd(regs + NAT_UFS_RUN) != 1 || rd(regs + NAT_UFS_BASE) != nat_ufs_pa ||
	    rd(regs + NAT_UFS_BASE_HI) != 0) {
		error = EIO;
	} else {
		wr(regs + NAT_UFS_DOOR, 1);
		if (!nat_ufs_idle()) {
			error = ETIMEDOUT;
			wr(regs + NAT_UFS_CLEAR, ~1u);
			if (!nat_ufs_idle()) {
				nat_ufs_failed = true;  /* do not reuse memory the controller might still own */
				printf("natrium ufs: timed-out DMA could not be stopped\n");
				return EIO;
			}
		}
		hakios_cache_invalidate((uintptr_t)dma, (uintptr_t)dma->data + size);
		if (rd(regs + NAT_UFS_IS) & 1) {
			wr(regs + NAT_UFS_IS, 1);
		}
	}
	wr(regs + NAT_UFS_RUN, 0);
	if (rd(regs + NAT_UFS_RUN) != 0) {
		nat_ufs_failed = true;
		return EIO;
	}
	wr(regs + NAT_UFS_BASE, old_lo);
	wr(regs + NAT_UFS_BASE_HI, old_hi);
	wr(regs + NAT_UFS_RUN, 1);
	hakios_barrier();
	if (rd(regs + NAT_UFS_RUN) != 1 || rd(regs + NAT_UFS_BASE) != old_lo ||
	    rd(regs + NAT_UFS_BASE_HI) != old_hi) {
		nat_ufs_failed = true;
		return EIO;
	}
	if (error) {
		return error;
	}
	if ((dma->list[0][2] & 0xff) || (response[0] & 0x3f) != 0x21 ||
	    (response[1] & 0x60) || response[3] || response[6] || response[7] ||
	    response[12] || response[13] || response[14] || response[15]) {
		printf("natrium ufs: read failed LUN %u LBA %u, OCS %x response %02x/%02x/%02x\n",
		    lun, lba, dma->list[0][2], response[0], response[6], response[7]);
		return EIO;
	}
	return 0;
}

static int
nat_ufs_open(dev_t dev, int flags, __unused int type, __unused struct proc *proc)
{
	if (minor(dev) >= sizeof(nat_ufs_samples) / sizeof(nat_ufs_samples[0])) {
		return ENXIO;
	}
	return (flags & FWRITE) ? EROFS : 0;
}

static int
nat_ufs_close(__unused dev_t dev, __unused int flags, __unused int type, __unused struct proc *proc)
{
	return 0;
}

static int
nat_ufs_read(dev_t dev, struct uio *uio, __unused int ioflag)
{
	unsigned sample = (unsigned)minor(dev);
	if (sample >= sizeof(nat_ufs_samples) / sizeof(nat_ufs_samples[0])) {
		return ENXIO;
	}
	off_t at = uio_offset(uio);
	size_t size = (size_t)nat_ufs_samples[sample].blocks * NAT_UFS_BLOCK;
	if (at < 0) {
		return EINVAL;
	}
	if ((uint64_t)at >= size || !uio_resid(uio)) {
		return 0;
	}
	size_t want = MIN(size - (size_t)at, (size_t)uio_resid(uio));
	uint8_t *copy = kalloc_data(want, Z_WAITOK);
	if (!copy) {
		return ENOMEM;
	}
	lck_mtx_lock(&nat_ufs_lock);
	int error = nat_ufs_transfer(nat_ufs_samples[sample].lun, 1, nat_ufs_samples[sample].blocks);
	if (!error) {
		memcpy(copy, nat_ufs_dma->data + at, want);
	}
	lck_mtx_unlock(&nat_ufs_lock);
	if (!error) {
		error = uiomove((caddr_t)copy, (int)want, uio);
	}
	kfree_data(copy, want);
	return error;
}

static const struct cdevsw nat_ufs_cdevsw = {
	.d_open = nat_ufs_open, .d_close = nat_ufs_close, .d_read = nat_ufs_read, .d_write = eno_rdwrt,
	.d_ioctl = eno_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat,
};

static uint32_t
nat_ufs_gpt32(const uint8_t *bytes)
{
	uint32_t value;
	memcpy(&value, bytes, sizeof(value));  /* natrium is little-endian */
	return value;
}

static uint64_t
nat_ufs_gpt64(const uint8_t *bytes)
{
	uint64_t value;
	memcpy(&value, bytes, sizeof(value));
	return value;
}

static bool
nat_ufs_gpt_name(const uint8_t *utf16, const char *name)
{
	for (; *name; name++, utf16 += 2) {
		if (utf16[0] != (uint8_t)*name || utf16[1] != 0) {
			return false;
		}
	}
	return utf16[0] == 0 && utf16[1] == 0;
}

static bool
nat_ufs_find_partition(unsigned i)
{
	if (nat_ufs_transfer(nat_ufs_partitions[i].lun, 1, nat_ufs_partitions[i].gpt_blocks)) {
		return false;
	}
	uint8_t *gpt = nat_ufs_dma->data;
	uint32_t header_size = nat_ufs_gpt32(gpt + 12);
	uint32_t header_crc = nat_ufs_gpt32(gpt + 16);
	uint64_t usable_first = nat_ufs_gpt64(gpt + 40), usable_last = nat_ufs_gpt64(gpt + 48);
	uint32_t entries = nat_ufs_gpt32(gpt + 80), entry_size = nat_ufs_gpt32(gpt + 84);
	size_t bytes = ((size_t)nat_ufs_partitions[i].gpt_blocks - 1) * NAT_UFS_BLOCK;
	if (memcmp(gpt, "EFI PART", 8) != 0 || header_size < 92 || header_size > NAT_UFS_BLOCK ||
	    nat_ufs_gpt64(gpt + 24) != 1 || nat_ufs_gpt64(gpt + 72) != 2 ||
	    usable_first > usable_last || usable_last > UINT32_MAX || entry_size != 128 ||
	    !entries || entries > bytes / entry_size) {
		return false;
	}
	bzero(gpt + 16, 4);
	if (crc32(0, gpt, header_size) != header_crc ||
	    crc32(0, gpt + NAT_UFS_BLOCK, entries * entry_size) != nat_ufs_gpt32(gpt + 88)) {
		return false;
	}
	uint64_t first = 0, count = 0;
	for (uint32_t entry = 0; entry < entries; entry++) {
		uint8_t *record = gpt + NAT_UFS_BLOCK + entry * entry_size;
		if ((nat_ufs_gpt64(record) || nat_ufs_gpt64(record + 8)) &&
		    nat_ufs_gpt_name(record + 56, nat_ufs_partitions[i].gpt_name)) {
			uint64_t lo = nat_ufs_gpt64(record + 32), hi = nat_ufs_gpt64(record + 40);
			if (count || lo < usable_first || lo > hi || hi > usable_last || hi - lo >= INT32_MAX) {
				return false;
			}
			first = lo;
			count = hi - lo + 1;
		}
	}
	nat_ufs_partitions[i].first = (uint32_t)first;
	nat_ufs_partitions[i].blocks = (uint32_t)count;
	return count != 0;
}

static bool
nat_ufs_find_apfs(unsigned i)
{
	DTEntry chosen;
	const void *property;
	unsigned int length;
	if (SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "natrium-ufs-apfs", &property, &length) != kSuccess ||
	    length != sizeof(nat_apfs_map)) {
		return false;
	}
	memcpy(&nat_apfs_map, property, sizeof(nat_apfs_map));
	if (memcmp(nat_apfs_map.magic, "NATAPFS1", 8) != 0 || !nat_apfs_map.count ||
	    nat_apfs_map.count > NAT_UFS_APFS_EXTENTS || !nat_ufs_find_partition(i))
		return false;
	uint32_t first = nat_ufs_partitions[i].first;
	uint32_t blocks = nat_ufs_partitions[i].blocks;
	/* Userdata bounds the mapped file's extents. The parent partition stays unavailable. */
	nat_ufs_partitions[i].blocks = 0;
	uint64_t total = 0;
	for (unsigned j = 0; j < nat_apfs_map.count; j++) {
		uint32_t lba = nat_apfs_map.extents[j].start, count = nat_apfs_map.extents[j].blocks;
		if (lba < first || !count || count > blocks || lba - first > blocks - count) {
			return false;
		}
		total += count;
	}
	uint32_t lba = nat_apfs_map.extents[0].start;
	if (total != nat_apfs_map.blocks || total > blocks ||
	    nat_ufs_transfer(nat_ufs_partitions[i].lun, lba, 1)) {
		return false;
	}
	uint8_t *nx = nat_ufs_dma->data;
	if (memcmp(nx + 32, "NXSB", 4) != 0 || nat_ufs_gpt32(nx + 36) != NAT_UFS_BLOCK ||
	    nat_ufs_gpt64(nx + 40) != total) {
		return false;
	}
	nat_ufs_partitions[i].first = lba;
	nat_ufs_partitions[i].blocks = (uint32_t)total;
	return true;
}

static void
nat_ufs_apfs_lba(uint32_t logical, uint32_t *physical, uint8_t *blocks)
{
	for (unsigned i = 0; i < nat_apfs_map.count; i++) {
		uint32_t count = nat_apfs_map.extents[i].blocks;
		if (logical < count) {
			*physical = nat_apfs_map.extents[i].start + logical;
			*blocks = (uint8_t)MIN(*blocks, count - logical);
			return;
		}
		logical -= count;
	}
	*blocks = 0;
}

static int
nat_ufs_block_open(dev_t dev, int flags, __unused int type, __unused struct proc *proc)
{
	unsigned i = (unsigned)minor(dev);
	if (i >= sizeof(nat_ufs_partitions) / sizeof(nat_ufs_partitions[0]) || !nat_ufs_partitions[i].blocks) {
		return ENXIO;
	}
	return (flags & FWRITE) ? EROFS : 0;
}

static int
nat_ufs_block_ioctl(dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *proc)
{
	unsigned i = (unsigned)minor(dev);
	if (i >= sizeof(nat_ufs_partitions) / sizeof(nat_ufs_partitions[0]) || !nat_ufs_partitions[i].blocks) {
		return ENXIO;
	}
	switch (command) {
	case DKIOCGETBLOCKSIZE:
		*(uint32_t *)data = nat_ufs_partitions[i].block_size;
		return 0;
	case DKIOCSETBLOCKSIZE: {
		uint32_t size = *(const uint32_t *)data;
		if (size < 512 || size > NAT_UFS_BLOCK || (size & (size - 1))) {
			return EINVAL;
		}
		nat_ufs_partitions[i].block_size = size;
		return 0;
	}
	case DKIOCGETPHYSICALBLOCKSIZE:
		*(uint32_t *)data = NAT_UFS_BLOCK;
		return 0;
	case DKIOCGETBLOCKCOUNT:
		*(uint64_t *)data = (uint64_t)nat_ufs_partitions[i].blocks * NAT_UFS_BLOCK / nat_ufs_partitions[i].block_size;
		return 0;
	case DKIOCISWRITABLE:
		*(uint32_t *)data = 0;
		return 0;
	default:
		return ENOTTY;
	}
}

static int
nat_ufs_block_size(dev_t dev)
{
	unsigned i = (unsigned)minor(dev);
	if (i >= sizeof(nat_ufs_partitions) / sizeof(nat_ufs_partitions[0]) || !nat_ufs_partitions[i].blocks) {
		return -1;
	}
	return (int)nat_ufs_partitions[i].block_size;
}

static void
nat_ufs_strategy(buf_t bp)
{
	unsigned i = (unsigned)minor(buf_device(bp));
	size_t done = 0, count = buf_count(bp);
	int error = nat_ufs_block_open(buf_device(bp), 0, 0, NULL);
	if (!error && !(buf_flags(bp) & B_READ)) {
		error = EROFS;
	}
	if (!error) {
		uint64_t sector = (uint64_t)buf_blkno(bp);
		uint32_t dev_block = nat_ufs_partitions[i].block_size;
		uint64_t size = (uint64_t)nat_ufs_partitions[i].blocks * NAT_UFS_BLOCK;
		if (sector > size / dev_block) {
			error = EINVAL;
		} else {
			uint64_t offset = sector * dev_block;
			size_t want = MIN((uint64_t)count, size - offset);
			uint8_t *dest = (uint8_t *)buf_dataptr(bp);
			lck_mtx_lock(&nat_ufs_lock);
			while (!error && done < want) {
				unsigned lead = (unsigned)(offset % NAT_UFS_BLOCK);
				size_t take = MIN(want - done, sizeof(nat_ufs_dma->data) - lead);
				uint8_t blocks = (uint8_t)((lead + take + NAT_UFS_BLOCK - 1) / NAT_UFS_BLOCK);
				uint32_t logical = (uint32_t)(offset / NAT_UFS_BLOCK);
				uint32_t lba = nat_ufs_partitions[i].first + logical;
				if (i == NAT_UFS_APFS_MINOR) {
					nat_ufs_apfs_lba(logical, &lba, &blocks);
					if (!blocks) {
						error = EIO;
						break;
					}
					take = MIN(take, (size_t)blocks * NAT_UFS_BLOCK - lead);
				}
				error = nat_ufs_transfer(nat_ufs_partitions[i].lun, lba, blocks);
				if (!error) {
					memcpy(dest + done, nat_ufs_dma->data + lead, take);
					done += take;
					offset += take;
				}
			}
			lck_mtx_unlock(&nat_ufs_lock);
		}
	}
	buf_seterror(bp, error);
	buf_setresid(bp, (uint32_t)(count - done));
	buf_biodone(bp);
}

static const struct bdevsw nat_ufs_bdevsw = {
	.d_open = nat_ufs_block_open, .d_close = nat_ufs_close, .d_strategy = nat_ufs_strategy,
	.d_ioctl = nat_ufs_block_ioctl, .d_dump = eno_dump, .d_psize = nat_ufs_block_size, .d_type = D_DISK,
};

static void
nat_ufs_init(void)
{
	vm_offset_t memory = 0;
	/* One contiguous, page-aligned allocation keeps descriptors and the data buffer disjoint. */
	vm_size_t size = round_page(sizeof(struct nat_ufs_dma));
	if (kmem_alloc_contig(kernel_map, &memory, size, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("natrium ufs: could not allocate diagnostic DMA memory\n");
		return;
	}
	nat_ufs_pa = kvtophys(memory);
	if (!nat_ufs_pa || nat_ufs_pa + size > (1ull << 32)) {
		printf("natrium ufs: diagnostic DMA memory is outside the 32-bit window\n");
		kmem_free(kernel_map, memory, size);
		return;
	}
	nat_ufs_dma = (struct nat_ufs_dma *)memory;
	nat_ufs_mmio = ml_io_map(0x00624000, PAGE_SIZE);
	if (!nat_ufs_mmio) {
		kmem_free(kernel_map, memory, size);
		return;
	}
	int major = cdevsw_add(-1, &nat_ufs_cdevsw);
	if (major < 0) {
		kmem_free(kernel_map, memory, size);
		return;
	}
	for (unsigned i = 0; i < sizeof(nat_ufs_samples) / sizeof(nat_ufs_samples[0]); i++) {
		(void)devfs_make_node(makedev(major, i), DEVFS_CHAR, UID_ROOT, GID_OPERATOR,
		    0400, "%s", nat_ufs_samples[i].node);
	}
	printf("natrium ufs: XNU GPT diagnostic devices registered\n");
	int block_major = bdevsw_add(-1, &nat_ufs_bdevsw);
	if (block_major < 0) {
		return;
	}
	for (unsigned i = 0; i < sizeof(nat_ufs_partitions) / sizeof(nat_ufs_partitions[0]); i++) {
		lck_mtx_lock(&nat_ufs_lock);
		bool found = i == NAT_UFS_APFS_MINOR ? nat_ufs_find_apfs(i) : nat_ufs_find_partition(i);
		lck_mtx_unlock(&nat_ufs_lock);
		if (found && devfs_make_node(makedev(block_major, i), DEVFS_BLOCK, UID_ROOT, GID_OPERATOR,
		    0400, "%s", nat_ufs_partitions[i].node) != NULL) {
			printf("natrium ufs: XNU block %s LUN %u first %u blocks %u\n", nat_ufs_partitions[i].node,
			    nat_ufs_partitions[i].lun, nat_ufs_partitions[i].first, nat_ufs_partitions[i].blocks);
		}
	}
}
