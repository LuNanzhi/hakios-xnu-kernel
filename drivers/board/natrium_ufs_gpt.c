/* Included by ufs.c. Diagnostic access to the two primary GPTs on natrium. */
#include "cache.h"
#include "mmio.h"
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

enum {
	NAT_UFS_CAP = 0x00, NAT_UFS_VER = 0x08, NAT_UFS_IS = 0x20,
	NAT_UFS_HCS = 0x30, NAT_UFS_HCE = 0x34, NAT_UFS_BASE = 0x50,
	NAT_UFS_BASE_HI = 0x54, NAT_UFS_DOOR = 0x58, NAT_UFS_CLEAR = 0x5c, NAT_UFS_RUN = 0x60,
	NAT_UFS_BLOCK = 4096, NAT_UFS_RESPONSE = 512, NAT_UFS_PRD = 1024,
};

static const struct {
	uint8_t lun, blocks;
	const char *node;
} nat_ufs_samples[] = {
	{ 0, 2, "natrium-gpt0" },
	{ 4, 3, "natrium-gpt4" },
};

struct nat_ufs_dma {
	uint32_t list[32][8];
	uint8_t upiu[NAT_UFS_PRD];
	uint32_t prd[4];
	uint8_t data[3 * NAT_UFS_BLOCK] __attribute__((aligned(NAT_UFS_BLOCK)));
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
nat_ufs_transfer(uint8_t lun, uint8_t blocks)
{
	vm_offset_t regs = nat_ufs_mmio;
	uint32_t old_lo = rd(regs + NAT_UFS_BASE), old_hi = rd(regs + NAT_UFS_BASE_HI);
	uint32_t size = (uint32_t)blocks * NAT_UFS_BLOCK;
	struct nat_ufs_dma *dma = nat_ufs_dma;
	uint8_t *response = dma->upiu + NAT_UFS_RESPONSE;

	if (nat_ufs_failed || rd(regs + NAT_UFS_CAP) != 0x0107001f || rd(regs + NAT_UFS_VER) != 0x00010100 ||
	    (rd(regs + NAT_UFS_HCE) & 1) == 0 || (rd(regs + NAT_UFS_HCS) & 3) != 3 ||
	    rd(regs + NAT_UFS_RUN) != 1 || rd(regs + NAT_UFS_DOOR) || (rd(regs + NAT_UFS_IS) & 1) ||
	    old_hi || !old_lo || (old_lo & 1023) || old_lo == nat_ufs_pa) {
		return EBUSY;
	}
	bzero(dma, sizeof(*dma));
	dma->upiu[0] = 0x01;
	dma->upiu[1] = 0x40;
	dma->upiu[2] = lun;
	dma->upiu[14] = (uint8_t)(size >> 8);
	dma->upiu[16] = 0x28;                 /* READ(10), LBA 1 */
	dma->upiu[21] = 1;
	dma->upiu[24] = blocks;
	dma->prd[0] = (uint32_t)(nat_ufs_pa + offsetof(struct nat_ufs_dma, data));
	dma->prd[3] = size - 1;
	dma->list[0][0] = 1u << 26;            /* SCSI device-to-host only */
	dma->list[0][2] = 0x0f;
	dma->list[0][4] = (uint32_t)(nat_ufs_pa + offsetof(struct nat_ufs_dma, upiu));
	dma->list[0][6] = ((NAT_UFS_RESPONSE / 4) << 16) | (NAT_UFS_RESPONSE / 4);
	dma->list[0][7] = ((NAT_UFS_PRD / 4) << 16) | 1;
	hakios_cache_flush((uintptr_t)dma, (uintptr_t)dma + sizeof(*dma));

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
		hakios_cache_invalidate((uintptr_t)dma, (uintptr_t)dma + sizeof(*dma));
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
	printf("natrium ufs: XNU LUN %u blocks %u, OCS %x response %02x/%02x/%02x, queue restored\n",
	    lun, blocks, dma->list[0][2], response[0], response[6], response[7]);
	if (error) {
		return error;
	}
	if ((dma->list[0][2] & 0xff) || (response[0] & 0x3f) != 0x21 ||
	    (response[1] & 0x60) || response[3] || response[6] || response[7] ||
	    response[12] || response[13] || response[14] || response[15]) {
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
	int error = nat_ufs_transfer(nat_ufs_samples[sample].lun, nat_ufs_samples[sample].blocks);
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
}
