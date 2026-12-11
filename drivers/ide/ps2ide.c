#include <linux/config.h>
#include <linux/types.h>
#include <linux/ide.h>
#include <linux/delay.h>
#include <linux/proc_fs.h>
#include <linux/string.h>
#include <asm/uaccess.h>
#include <asm/ide.h>
#include <asm/hdreg.h>
#include <asm/bootinfo.h>
#include <asm/ps2/irq.h>
#include <asm/ps2/speed.h>

#include "ide_modes.h"

#ifdef CONFIG_PS2_MMCEFS
extern void mmcecon_sync(void);	/* fs/mmcefs/mmcecon.c */
#define CON_SYNC()	mmcecon_sync()
#else
#define CON_SYNC()	do { } while (0)
#endif

#define IFC_ATA_RST	0x80

#ifdef DEBUG
#define DPRINT(fmt, args...) \
	do { \
		printk("ps2ide: " fmt, ## args); \
	} while (0)
#define DPRINTK(fmt, args...) \
	do { \
		printk(fmt, ## args); \
	} while (0)
#else
#define DPRINT(fmt, args...) do {} while (0)
#define DPRINTK(fmt, args...) do {} while (0)
#endif

extern int ps2_pccard_present;

#define AIF_HDD_TCFG	0xb8000040
#define AIF_HDD_BASE	0xb8000060
#define PS2_HDD_BASE	0xb4000040

static int ps2_ide_offsets[IDE_NR_PORTS] __initdata = {
	0x00, 0x02, 0x04, 0x06, 0x08, 0x0a, 0x0c, 0x0e, 0x1c, -1
};

static void ps2_dev9_reset(void)
{
	volatile u8 *if_ctrl_reg = SPD_R_IF_CTRL;
	u8 if_ctrl;
	u8 rev1;
	u8 rev3;
	u16 rev20;

	rev1 = *SPD_R_REV_1;
	rev3 = *SPD_R_REV_3;
	rev20 = *(volatile u16 *)(DEV9M_BASE + 0x20);
	printk(KERN_INFO "ps2ide: DEV9 rev1=0x%02x rev3=0x%02x id=0x%04x, resetting...\n",
	       rev1, rev3, rev20);
	if_ctrl = *if_ctrl_reg;
	*if_ctrl_reg = IFC_ATA_RST;
	udelay(100);
	*if_ctrl_reg = if_ctrl;
	mdelay(20);
}

static void ps2_ide_select(ide_drive_t *drive)
{
	int retry;
	ide_hwif_t *hwif = HWIF(drive);

	if (drive->drive_data || drive->select.b.unit)
		return;

	DPRINT("waiting for spinup... 0x%x\n", hwif->io_ports[0]);
	for (retry = 0; retry < 160; retry++) { /* 50msec X 160 = 8sec */
		/* write select command */
		OUT_BYTE(drive->select.all, hwif->io_ports[IDE_SELECT_OFFSET]);

		/* see if we've select successfully */
		if (IN_BYTE(hwif->io_ports[IDE_SELECT_OFFSET]) ==
		    drive->select.all) {
			DPRINTK(": OK\n");
			break;
		}
		/* wait 50msec */
		mdelay(50);
	}
	DPRINTK("\n");
	drive->drive_data = 1;
}

#ifdef CONFIG_T10000_AIFHDD
static void ps2_aif_ide_tune_drive(ide_drive_t *drive, byte mode_wanted)
{
	ide_pio_data_t d;
	int mode = 0;
	int unit = -1;
	int i;

	for (i = 0; i < MAX_DRIVES; i++) {
		if (&HWIF(drive)->drives[i] == drive) {
			unit = i;
			break;
		}
	}

	ide_get_best_pio_mode(drive, mode_wanted, 4, &d);
	mode = (d.use_iordy << 3) | d.pio_mode;
	printk("%s: AIF tune: unit%d, mode=%d\n", drive->name, unit, d.pio_mode);
	switch (unit) {
	case 0:
		outb((inb(AIF_HDD_TCFG) & 0xf0) + mode, AIF_HDD_TCFG);
		break;
	case 1:
		outb((inb(AIF_HDD_TCFG) & 0x0f) + (mode << 4), AIF_HDD_TCFG);
		break;
	default:
		break;
	}
}
#endif

static int ps2_ide_default_irq(ide_ioreg_t base)
{
	return 0;
}

static ide_ioreg_t ps2_ide_default_io_base(int index)
{
	return 0;
}

static void ps2_ide_init_hwif_ports (hw_regs_t *hw, ide_ioreg_t data_port,
                                     ide_ioreg_t ctrl_port, int *irq)
{
}

static int ps2_ide_request_irq(unsigned int irq,
                                void (*handler)(int,void *, struct pt_regs *),
                                unsigned long flags, const char *device,
                                void *dev_id)
{
	return request_irq(irq, handler, flags|SA_SHIRQ, device, dev_id);
}

static void ps2_ide_free_irq(unsigned int irq, void *dev_id)
{
	free_irq(irq, dev_id);
}

static int ps2_ide_check_region(ide_ioreg_t from, unsigned int extent)
{
	return check_region(from, extent);
}

static void ps2_ide_request_region(ide_ioreg_t from, unsigned int extent,
                                    const char *name)
{
	request_region(from, extent, name);
}

static void ps2_ide_release_region(ide_ioreg_t from, unsigned int extent)
{
	release_region(from, extent);
}

struct ide_ops ps2_ide_ops = {
	&ps2_ide_default_irq,
	&ps2_ide_default_io_base,
	&ps2_ide_init_hwif_ports,
	&ps2_ide_request_irq,
	&ps2_ide_free_irq,
	&ps2_ide_check_region,
	&ps2_ide_request_region,
	&ps2_ide_release_region
};

#ifdef CONFIG_T10000_AIFHDD
void __init ps2_aif_register(void)
{
	hw_regs_t hw;
	ide_hwif_t *hwif;
	int index;
	int i;

	ide_setup_ports(&hw, (ide_ioreg_t)AIF_HDD_BASE, ps2_ide_offsets,
			0, 0, NULL, IRQ_SBUS_AIF);
	index = ide_register_hw(&hw, NULL);

	hwif = &ide_hwifs[index];
	hwif->tuneproc = ps2_aif_ide_tune_drive;
	for (i = 0; i < MAX_DRIVES; i++)
		hwif->drives[i].autotune = 1;
}
#endif

#ifdef CONFIG_BLK_DEV_PS2_IDEDMA
void ps2_ide_setup_dma(ide_hwif_t *hwif);
#endif

/*
 * Booted from a disk image on the MMCE (vhdd.c took major 3 before
 * ide_init()): the HDD/adapter is not touched at boot at all.  ide1 is
 * reserved for it (/dev/hdc, major 22) and probed later, by hand, with
 * "echo dma > /proc/ps2ide" or "echo pio > /proc/ps2ide" -- for testing
 * third-party adapters (GameStar) with a working system and the MMCE
 * console.  Every step is pushed out to the console at once, so if the
 * probe hangs the machine the last line shows where.
 */
#ifdef CONFIG_PS2_MMCEFS
extern int vhdd_registered;
#endif
static int late_index = -1;
static int late_mode;		/* 1 MMCE root: by hand, 2 GameStar: at root */
static int late_done;

static int ps2ide_late_probe(int dma)
{
	ide_hwif_t *hwif = &ide_hwifs[late_index];
	hw_regs_t hw;
	int index;

	printk(KERN_INFO "ps2ide: probing the HDD on %s (%s)\n", hwif->name,
	       dma ? "DMA" : "PIO");
	CON_SYNC();
	ps2_dev9_reset();
	CON_SYNC();
#ifdef CONFIG_BLK_DEV_PS2_IDEDMA
	if (dma) {
		ps2_ide_setup_dma(hwif);
		CON_SYNC();
	}
#endif
	memcpy(&hw, &hwif->hw, sizeof(hw));
	index = ide_register_hw(&hw, NULL);	/* probe, partitions, ide-disk */
	printk(KERN_INFO "ps2ide: %s probe done: index %d, present %d\n",
	       hwif->name, index, hwif->present);
	CON_SYNC();
	return 0;
}

static int ps2ide_proc_write(struct file *file, const char *buffer,
			     unsigned long count, void *data)
{
	char buf[8];
	int dma;

	if (count >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, buffer, count))
		return -EFAULT;
	buf[count] = 0;
	if (!strncmp(buf, "dma", 3))
		dma = 1;
	else if (!strncmp(buf, "pio", 3))
		dma = 0;
	else
		return -EINVAL;
	if (late_done++)
		return -EBUSY;
	ps2ide_late_probe(dma);
	return count;
}

/*
 * Adapters without the SPEED chip (GameStar and other SATA clones, DEV9 id
 * 0xffff instead of 1): probed at boot, the IOP hung right after (in the
 * ps2sysconf RPC), while the same PIO probe after the rest of the drivers
 * worked (2026-12-05).  So the disk is probed here, from prepare_namespace()
 * right before the root is mounted, in PIO: multi-block DMA reads hang the
 * machine on these adapters ("ps2idedma" keeps the old way, with DMA).
 */
int __init ps2ide_root_probe(void)
{
	if (late_mode != 2 || late_done++)
		return 0;
	ps2ide_late_probe(0);
	return 1;
}

/* boot steps after the late probe, pushed out at once (GameStar debugging) */
void ps2ide_boot_step(const char *what)
{
	if (late_mode != 2)
		return;
	printk(KERN_INFO "ps2ide: %s\n", what);
	CON_SYNC();
}

int ps2ide_force_dma;	/* "ps2idedma": DMA also where PIO is the default */

static int __init ps2ide_dma_setup(char *str)
{
	ps2ide_force_dma = 1;
	return 1;
}
__setup("ps2idedma", ps2ide_dma_setup);

void __init ps2_hdd_register(void)
{
	hw_regs_t hw;
	ide_hwif_t *hwif;
	int index;
	int late = 0;

#ifdef CONFIG_PS2_MMCEFS
	if (vhdd_registered) {
		/* a non-zero data port makes ide_register_hw() skip slot 0,
		 * noprobe keeps it unprobed */
		ide_hwifs[0].hw.io_ports[IDE_DATA_OFFSET] = ~0UL;
		ide_hwifs[0].noprobe = 1;
		late = 1;
	} else
#endif
	if (*(volatile u16 *)(DEV9M_BASE + 0x20) != 1 && !ps2ide_force_dma)
		late = 2;
	else
		ps2_dev9_reset();

	ide_setup_ports(&hw, (ide_ioreg_t)PS2_HDD_BASE, ps2_ide_offsets,
			0, 0, NULL, IRQ_SBUS_PCIC);
	index = ide_register_hw(&hw, NULL);

	hwif = &ide_hwifs[index];
	hwif->selectproc = ps2_ide_select;
	if (late) {
		hwif->noprobe = 1;	/* until probed late */
		late_index = index;
		late_mode = late;
		if (late == 1) {
			struct proc_dir_entry *e;

			e = create_proc_entry("ps2ide", S_IFREG | S_IWUSR,
					      NULL);
			if (e)
				e->write_proc = ps2ide_proc_write;
			printk(KERN_INFO "ps2ide: HDD not probed (root on "
			       "MMCE); echo dma|pio > /proc/ps2ide probes it "
			       "as %s\n", hwif->name);
		} else
			printk(KERN_INFO "ps2ide: adapter without SPEED "
			       "(GameStar?): %s probed in PIO before the root "
			       "is mounted; \"ps2idedma\" for the old way\n",
			       hwif->name);
		return;
	}
#ifdef CONFIG_BLK_DEV_PS2_IDEDMA
	ps2_ide_setup_dma(hwif);
#endif
}

void __init ps2_ide_init(void)
{
#ifdef CONFIG_T10000_AIFHDD
	if (mips_machtype == MACH_T10000)
		ps2_aif_register();
#endif

	if (ps2_pccard_present == 0x0100)
		ps2_hdd_register();
}

#ifndef WIN_FLUSH_CACHE
#define WIN_FLUSH_CACHE 0xE7
#endif

void ps2ide_power_off(void)
{
	int i, j;
	ide_hwif_t *hwif;
	ide_drive_t *drive;

	for (i = 0; i < MAX_HWIFS; i++) {
		hwif = &ide_hwifs[i];
		if (!hwif->present)
			continue;
		for (j = 0; j < MAX_DRIVES; j++) {
			drive = &hwif->drives[j];
			if (!drive->present || drive->media != ide_disk)
				continue;
			printk(KERN_INFO "ps2ide: Flushing write cache on %s...\n", drive->name);
			ide_wait_cmd(drive, WIN_FLUSH_CACHE, 0, 0, 0, NULL);
			printk(KERN_INFO "ps2ide: Parking heads (standby immediate) on %s...\n", drive->name);
			ide_wait_cmd(drive, WIN_STANDBYNOW1, 0, 0, 0, NULL);
		}
	}
}
