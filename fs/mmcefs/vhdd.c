/*
 *  linux/fs/mmcefs/vhdd.c
 *
 *  Virtual HDD: a disk image file as the PS2 hard disk, on the SD card of
 *  an MMCE (SD2PSX, MemCard PRO2), of an MX4SIO or on a USB drive (any IOP
 *  file device reached through fileXio; UDPFS can follow).  Block major 3, so the image
 *  becomes /dev/hda and its APA partitions /dev/hdaN, exactly as on the
 *  internal HDD.  Everything above the block layer (APA parsing, ps2fs,
 *  ext2/ext3, swap, pfsd, bn) is unchanged.  Named mmcehd until 2026-12-11;
 *  /proc/mmcehd stays as an alias of /proc/vhdd.
 *
 *  Only with root=/dev/mmce, root=/dev/usb, root=/dev/mx4sio or the boot
 *  parameter "mmce" ("mmce=<IOP path>"); without them the kernel uses the
 *  internal HDD as before.  The image is a plain file (default
 *  mmce0:/PSBBN/psbbn.img, then mmce1:; usb0: for root=/dev/usb, mx4sio:
 *  for root=/dev/mx4sio) reached through fileXio (fxio.c), the
 *  same path as mmcefs, so /mnt/mmce keeps working next to it.  The IOP
 *  modules are built into the kernel, since /lib/modules lies inside the
 *  image.
 *
 *  blk_dev_init() calls vhdd_init() right before ide_init(): the request
 *  cache exists by then, and if the image is usable major 3 is taken first
 *  and ps2ide.c puts the internal disk on ide1 instead (/dev/hdc, major
 *  22), so it can still be read, copied to or tested with the image as
 *  root.  If the image is missing or broken, nothing is registered and the
 *  kernel boots from the HDD.
 *
 *  This file is subject to the terms and conditions of the GNU General
 *  Public License Version 2. See the file "COPYING" in the main
 *  directory of this archive for more details.
 */

#include <linux/config.h>
#include <linux/kernel.h>
#include <stdarg.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/blkdev.h>
#include <linux/blkpg.h>
#include <linux/genhd.h>
#include <linux/hdreg.h>
#include <linux/major.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/notifier.h>
#include <linux/smp_lock.h>
#include <linux/blk.h>		/* no MAJOR_NR: 3 is also the old hd.c */
#include <asm/uaccess.h>
#include <asm/byteorder.h>
#include <asm/semaphore.h>
#include <asm/ps2/loadfile.h>

#include "mmcefs.h"

#ifndef MODULE		/* the root disk cannot come from a module */

#include "irx_blobs.h"	/* irx_iomanx[], irx_filexio[], irx_mmceman[] */

#define MAJOR_NR	IDE0_MAJOR	/* /dev/hda */
#define VHDD_SHIFT	6
#define VHDD_MINORS	(1 << VHDD_SHIFT)
#define VHDD_MAX_SECT	64	/* sectors per request (32 KiB) */
#define VHDD_SEEK_SET	0
#define VHDD_SEEK_CUR	1
#define VHDD_SEEK_END	2
#define APA_MAGIC	0x00415041	/* "APA\0" */
#define APA_MAX_PARTS	256

static int vhdd_wanted;
int vhdd_registered;			/* ps2ide.c: HDD goes to ide1 */
int vhdd_usb_active;			/* usb-ohci-ps2.c: USB owned by IOP */
static int vhdd_usb_wanted;
int vhdd_mx4sio_active;			/* super.c: no mmceman.irx */
static int vhdd_mx4sio_wanted;
static char vhdd_param[128];
static char vhdd_path[128];		/* the IOP path: massN: for USB/MX4SIO */
static char vhdd_name[128];		/* ReNavi's name: usbN:, mx4sio: */

static int vhdd_fd = -1;
static loff_t vhdd_pos = -1;		/* current file offset on IOP, or -1 */
static unsigned long vhdd_capacity;	/* sectors */
static unsigned long vhdd_apa_end;	/* end of the last APA partition */
static u8 *vhdd_stage;		/* FX_IOBUF bytes */

static struct hd_struct vhdd_part[VHDD_MINORS];
static int vhdd_sizes[VHDD_MINORS];
static int vhdd_blksizes[VHDD_MINORS];
static int vhdd_hardsect[VHDD_MINORS];
static int vhdd_maxsect[VHDD_MINORS];
static int vhdd_usage[VHDD_MINORS];
static DECLARE_MUTEX(vhdd_part_sem);
static DECLARE_MUTEX(vhdd_reval_sem);
static struct gendisk vhdd_gendisk;

static DECLARE_WAIT_QUEUE_HEAD(vhdd_wait);

static unsigned long st_reads, st_writes, st_rsect, st_wsect, st_errors;
static unsigned long st_retries, st_seeks;
static unsigned long st_busy;		/* jiffies spent in transfers */
static int st_unknown_ioctls;

/*
 * The last vhdd messages, repeated by vhdd_root_report() when the root
 * cannot be mounted: on the boot screen the reason has scrolled away by then.
 */
#define VHDD_LOG_LINES 4
static char vhdd_last[VHDD_LOG_LINES][100];
static int vhdd_last_n;

static void vhdd_log(const char *fmt, ...)
{
	char *b = vhdd_last[vhdd_last_n++ % VHDD_LOG_LINES];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(b, sizeof(vhdd_last[0]), fmt, ap);
	va_end(ap);
	printk("%s", b);
}

/* Called by mount_root() just before the "Unable to mount root fs" panic */
void vhdd_root_report(void)
{
	int i, n = vhdd_last_n;
	char *b;

	if (!vhdd_wanted) {
		printk("vhdd: not asked for (root=/dev/mmce, root=/dev/usb, "
		       "root=/dev/mx4sio or mmce[=path]), root is the internal "
		       "HDD\n");
		return;
	}
	for (i = n > VHDD_LOG_LINES ? n - VHDD_LOG_LINES : 0; i < n; i++) {
		b = vhdd_last[i % VHDD_LOG_LINES];
		if (b[0] == '<' && b[1] && b[2] == '>')
			b += 3;		/* drop the log level */
		printk("%s", b);
	}
}

/*
 * "mmce" uses the default image paths, "mmce=<path>" one IOP path such as
 * mmce1:/PSBBN/psbbn.img.  From Sony's boot loader use its --root/-rt
 * argument "/dev/mmce" instead (see vhdd_root_wanted()).
 */
static int __init vhdd_setup(char *s)
{
	if (*s == '=') {
		strncpy(vhdd_param, s + 1, sizeof(vhdd_param) - 1);
		vhdd_wanted = 1;
		return 1;
	}
	if (*s == 0) {
		vhdd_wanted = 1;
		return 1;
	}
	return 0;		/* "mmcefoo": not ours */
}
__setup("mmce", vhdd_setup);

/* --- IOP side ------------------------------------------------------ */

static int __init vhdd_load_irx(const char *name, const u8 *image,
				  int size)
{
	int rv, modres = -1;

	rv = ps2_load_module_buffer(image, size, NULL, 0, &modres);
	if (rv < 0)
		vhdd_log(KERN_ERR "vhdd: loading %s failed (%d)\n", name, rv);
	else if (modres == 1)
		vhdd_log(KERN_WARNING "vhdd: %s did not stay resident\n",
		       name);
	else
		vhdd_log(KERN_INFO "vhdd: loaded built-in %s (IOP module "
		       "%d)\n", name, rv);
	return rv < 0 ? rv : 0;
}

/* Bind fileXio, loading iomanX and fileXio if it is not serving yet */
static int mmceman_loaded;

static int __init vhdd_load_mmceman(void)
{
	if (mmceman_loaded)
		return 0;
	if (vhdd_mx4sio_wanted)
		return -EBUSY;	/* the MX4SIO has the memory card port */
	mmceman_loaded = 1;
	return vhdd_load_irx("mmceman.irx", irx_mmceman,
			       sizeof(irx_mmceman));
}

static int usb_loaded;

static int __init vhdd_load_usb(void)
{
	int rv, modres = -1;

	if (usb_loaded)
		return 0;
	usb_loaded = 1;
	rv = vhdd_load_irx("bdm.irx", irx_bdm, sizeof(irx_bdm));
	if (rv < 0)
		return rv;
	rv = vhdd_load_irx("bdmfs_fatfs.irx", irx_bdmfs_fatfs,
			     sizeof(irx_bdmfs_fatfs));
	if (rv < 0)
		return rv;
	/* Release INT_USB from Sony IOPRP SBUS relay before usbd claims it */
	ps2_load_module_buffer(irx_usb_unclaim, sizeof(irx_usb_unclaim),
			       NULL, 0, &modres);
	vhdd_usb_active = 1;
	modres = -1;
	rv = ps2_load_module_buffer(irx_usbd_mini, sizeof(irx_usbd_mini),
				    NULL, 0, &modres);
	if (rv < 0 || modres == 1) {
		vhdd_log(KERN_ERR "vhdd: loading usbd_mini.irx failed (%d, %d)\n",
		       rv, modres);
		return rv < 0 ? rv : -ENODEV;
	}
	vhdd_log(KERN_INFO "vhdd: loaded built-in usbd_mini.irx (IOP module %d)\n",
	       rv);
	return vhdd_load_irx("usbmass_bd_mini.irx", irx_usbmass_bd_mini,
			       sizeof(irx_usbmass_bd_mini));
}

/*
 * The MX4SIO: an SD card adapter in memory card slot 2, an SPI block device
 * for bdm.  mx4sio_bd hooks sio2man (the Sony SIO2MAN v2.x of the Linux
 * IOP image) and keeps its port 3 for itself; mmceman drives the same port
 * its own way, so it is never loaded then.  USB stays with Linux, so the
 * card is the only BDM device: "mass0:".
 */
static int __init vhdd_load_mx4sio(void)
{
	int rv;

	rv = vhdd_load_irx("bdm.irx", irx_bdm, sizeof(irx_bdm));
	if (rv < 0)
		return rv;
	rv = vhdd_load_irx("bdmfs_fatfs.irx", irx_bdmfs_fatfs,
			     sizeof(irx_bdmfs_fatfs));
	if (rv < 0)
		return rv;
	rv = vhdd_load_irx("mx4sio_bd_mini.irx", irx_mx4sio_bd_mini,
			     sizeof(irx_mx4sio_bd_mini));
	if (rv == 0)
		vhdd_mx4sio_active = 1;
	return rv;
}

/* "mx4sio:/x", "mx4sio0:/x", "mass0:/x" or "/x" -> "mass0:/x" */
static void __init vhdd_mx4sio_path(char *out, int size, const char *param)
{
	const char *colon = strchr(param, ':');

	if (!param[0])
		param = "/PSBBN/psbbn.img";
	else if (colon)
		param = colon + 1;
	snprintf(out, size, "mass0:%s%s", param[0] == '/' ? "" : "/", param);
}

static int __init vhdd_prepare_fileio(void)
{
	int rv;

	fx_lock();
	rv = fx_bind();
	fx_unlock();
	if (rv == -ENODEV) {
		vhdd_load_irx("iomanX.irx", irx_iomanx, sizeof(irx_iomanx));
		vhdd_load_irx("fileXio.irx", irx_filexio,
				sizeof(irx_filexio));
		fx_lock();
		rv = fx_bind();
		fx_unlock();
	}
	if (rv) {
		vhdd_log(KERN_ERR "vhdd: fileXio RPC service not available "
		       "(%d)\n", rv);
		return rv;
	}
	/*
	 * One MMCE/USB command per request instead of two: every command
	 * costs the card a fixed delay (MemCard PRO2: a lot of it).
	 */
	fx_lock();
	rv = fx_set_rwbuf(FX_IOBUF);
	if (rv < 0)
		fx_set_rwbuf(16 * 1024);
	fx_unlock();
	if (rv < 0)
		printk(KERN_INFO "vhdd: fileXio buffer stays 16 KiB (%d)\n", rv);
	return 0;
}

static int __init vhdd_open(const char *path)
{
	int fd;

	fx_lock();
	fd = fx_open(path, FX_O_RDWR, 0);
	fx_unlock();
	return fd;
}

/*
 * Seek with a few retries; called with fx_lock() held.  The card answers an
 * MMCE lseek64 within mmceman's 1 s timeout or the call returns -1: a long
 * seek in a big image can miss it once (MemCard PRO2, 2026-12-11).
 */
static int vhdd_seek32;	/* the card has no 64-bit lseek (MemCard PRO2) */

/*
 * SEEK_SET through the 32-bit lseek: SEEK_SET up to 2 GiB, then SEEK_CUR
 * steps.  The card keeps a 64-bit position, the reply only has its low
 * 32 bits; vhdd_check_apa() reads headers all over the image and checks
 * their own sector numbers, so a card that wraps at 4 GiB is caught there,
 * before anything is written.
 */
static loff_t vhdd_seek_emul(int fd, loff_t pos)
{
	loff_t left = pos;
	int step = left > 0x7fffffff ? 0x7fffffff : (int)left;
	u32 r = fx_lseek(fd, step, VHDD_SEEK_SET);

	left -= step;
	while (left > 0) {
		step = left > 0x7fffffff ? 0x7fffffff : (int)left;
		r = fx_lseek(fd, step, VHDD_SEEK_CUR);
		left -= step;
	}
	if (r != (u32)pos) {
		vhdd_log(KERN_ERR "vhdd: lseek(%Ld) gave %08x\n",
			   (long long)pos, r);
		return -1;
	}
	return pos;
}

static loff_t vhdd_seek(int fd, loff_t pos, int whence)
{
	loff_t r = -1;
	int i;

	if (vhdd_seek32 && whence == VHDD_SEEK_SET)
		return vhdd_seek_emul(fd, pos);
	for (i = 0; i < 3; i++) {
		r = fx_lseek64(fd, pos, whence);
		if (r >= 0 && (whence != VHDD_SEEK_SET || r == pos))
			return r;
	}
	vhdd_log(KERN_ERR "vhdd: lseek64(%Ld, %d) failed: %Ld\n",
		   (long long)pos, whence, (long long)r);
	if (whence == VHDD_SEEK_SET && !vhdd_seek32) {
		vhdd_seek32 = 1;
		vhdd_log(KERN_INFO "vhdd: using the 32-bit lseek\n");
		return vhdd_seek_emul(fd, pos);
	}
	return -1;
}

/* Read @count sectors at @lba into @buf; called with fx_lock() held */
static int vhdd_read_locked(unsigned long lba, void *buf, int count)
{
	loff_t pos = (loff_t)lba << 9;
	int done = 0, n, want = count << 9;

	if (vhdd_seek(vhdd_fd, pos, VHDD_SEEK_SET) != pos) {
		vhdd_pos = -1;
		return -EIO;
	}
	while (done < want) {
		n = fx_read(vhdd_fd, (u8 *)buf + done, want - done);
		if (n <= 0) {
			vhdd_pos = -1;
			return n < 0 ? n : -EIO;
		}
		done += n;
	}
	vhdd_pos = pos + done;
	return 0;
}

/* Sequential read speed of the image, for hardware reports */
static void __init vhdd_bench(void)
{
	unsigned long t;
	int i, r, n = 0;

	fx_lock();
	t = jiffies;
	if (vhdd_seek(vhdd_fd, 0, VHDD_SEEK_SET) == 0)
		for (i = 0; i < 8; i++) {
			r = fx_read(vhdd_fd, vhdd_stage, FX_IOBUF);
			if (r <= 0)
				break;
			n += r;
		}
	t = jiffies - t;
	vhdd_pos = -1;
	fx_unlock();
	printk(KERN_INFO "vhdd: read %d KiB in %lu ms%s\n", n >> 10,
	       t * 1000 / HZ, vhdd_seek32 ? ", 32-bit lseek" : "");
}

/*
 * The image must start with an intact APA chain that ends inside it.
 * Reading every header also proves that 64-bit seeks reach the end of a
 * large image.
 */
static int __init vhdd_check_apa(void)
{
	u32 *h = (u32 *)vhdd_stage;
	unsigned long lba = 0;
	u32 sum;
	int i, n, rv;

	for (n = 0; n < APA_MAX_PARTS; n++) {
		fx_lock();
		rv = vhdd_read_locked(lba, h, 2);
		fx_unlock();
		if (rv) {
			vhdd_log(KERN_ERR "vhdd: cannot read the APA header "
			       "at sector %lu (%d)\n", lba, rv);
			return -EIO;
		}
		for (sum = 0, i = 1; i < 256; i++)
			sum += le32_to_cpu(h[i]);
		if (le32_to_cpu(h[1]) != APA_MAGIC ||
		    le32_to_cpu(h[0]) != sum) {
			vhdd_log(KERN_ERR "vhdd: no valid APA header at sector "
			       "%lu\n", lba);
			return -EINVAL;
		}
		if (le32_to_cpu(h[16]) != lba || !le32_to_cpu(h[17]) ||
		    le32_to_cpu(h[17]) > vhdd_capacity - lba) {
			vhdd_log(KERN_ERR "vhdd: APA partition at sector %lu "
			       "does not fit the image\n", lba);
			return -EINVAL;
		}
		if (lba + le32_to_cpu(h[17]) > vhdd_apa_end)
			vhdd_apa_end = lba + le32_to_cpu(h[17]);
		lba = le32_to_cpu(h[2]);	/* next */
		if (lba == 0)
			return n + 1;
		if (lba >= vhdd_capacity) {
			vhdd_log(KERN_ERR "vhdd: APA chain leaves the image "
			       "(sector %lu)\n", lba);
			return -EINVAL;
		}
	}
	vhdd_log(KERN_ERR "vhdd: APA chain does not end\n");
	return -EINVAL;
}

/* Find, open and check the image; leaves it open in vhdd_fd */
static int __init vhdd_find_image(void)
{
	static const char *defaults[] = {
		"mmce0:/PSBBN/psbbn.img", "mmce1:/PSBBN/psbbn.img", NULL
	};
	const char *one[2];
	const char **paths = defaults;
	char norm[128];
	loff_t size;
	int i, tries, fd = -ENOENT, parts, rv, apa_size = 0;

	if (vhdd_param[0]) {
		one[0] = vhdd_param;
		one[1] = NULL;
		paths = one;
	}
	if (vhdd_mx4sio_wanted ||
	    (vhdd_param[0] && strncmp(vhdd_param, "mx4sio", 6) == 0)) {
		vhdd_mx4sio_wanted = 1;
		vhdd_mx4sio_path(norm, sizeof(norm), vhdd_param);
		if (vhdd_load_mx4sio() == 0) {
			/* the card is detected by a thread of mx4sio_bd */
			for (tries = 0; tries < 8; tries++) {
				fd = vhdd_open(norm);
				if (fd >= 0) {
					strcpy(vhdd_path, norm);
					snprintf(vhdd_name, sizeof(vhdd_name),
						 "mx4sio:%s", norm + 6);
					break;
				}
				current->state = TASK_INTERRUPTIBLE;
				schedule_timeout(HZ);
			}
			if (fd < 0)
				vhdd_log(KERN_INFO "vhdd: %s (MX4SIO): cannot "
					 "open (%d)\n", norm, fd);
		}
	} else if (vhdd_usb_wanted ||
	    (vhdd_param[0] &&
	     (strncmp(vhdd_param, "mass", 4) == 0 ||
	      strncmp(vhdd_param, "usb", 3) == 0))) {
		if (!vhdd_param[0]) {
			strcpy(norm, "mass0:/PSBBN/psbbn.img");
		} else if (strncmp(vhdd_param, "usb:", 4) == 0) {
			strcpy(norm, "mass0:");
			strncpy(norm + 6, vhdd_param + 4, sizeof(norm) - 7);
			norm[sizeof(norm) - 1] = 0;
		} else if (strncmp(vhdd_param, "usb", 3) == 0 &&
			   vhdd_param[3] >= '0' && vhdd_param[3] <= '9' &&
			   vhdd_param[4] == ':') {
			strcpy(norm, "mass");
			strncpy(norm + 4, vhdd_param + 3, sizeof(norm) - 5);
			norm[sizeof(norm) - 1] = 0;
		} else {
			strncpy(norm, vhdd_param, sizeof(norm) - 1);
			norm[sizeof(norm) - 1] = 0;
		}

		if (vhdd_load_usb() == 0) {
			for (tries = 0; tries < 8; tries++) {
				fd = vhdd_open(norm);
				if (fd >= 0) {
					strcpy(vhdd_path, norm);
					break;
				}
				current->state = TASK_INTERRUPTIBLE;
				schedule_timeout(HZ);
			}
			if (fd < 0)
				vhdd_log(KERN_INFO "vhdd: %s: cannot open (%d)\n",
				       norm, fd);
		}
	} else {
		for (i = 0; paths[i]; i++) {
			fd = vhdd_open(paths[i]);
			if (fd == -ENODEV && !mmceman_loaded) {
				/* no mmceN: device yet */
				vhdd_load_mmceman();
				fd = vhdd_open(paths[i]);
			}
			if (fd >= 0) {
				strcpy(vhdd_path, paths[i]);
				break;
			}
			vhdd_log(KERN_INFO "vhdd: %s: cannot open (%d)\n",
			       paths[i], fd);
		}
	}
	if (fd < 0)
		return fd;
	vhdd_fd = fd;
	if (!vhdd_name[0])
		strcpy(vhdd_name, vhdd_path);

	fx_lock();
	size = vhdd_seek(fd, 0, VHDD_SEEK_END);
	if (size < 0) {
		/* the size from the directory entry instead */
		struct fx_stat st;

		vhdd_seek32 = 1;
		rv = fx_getstat(vhdd_path, &st);
		if (rv == 0) {
			size = ((loff_t)st.hisize << 32) | st.size;
			vhdd_log(KERN_INFO "vhdd: size from getstat: "
				   "%Ld\n", (long long)size);
		} else {
			/* the APA chain gives the size (vhdd_check_apa) */
			vhdd_log(KERN_INFO "vhdd: getstat failed (%d), "
				   "32-bit size %08x; size from the APA chain\n",
				   rv, fx_lseek(fd, 0, VHDD_SEEK_END));
			size = 0;
		}
	}
	vhdd_pos = -1;
	fx_unlock();
	if (size == 0 && vhdd_seek32) {
		size = 0xffffffffULL << 9;	/* until the chain is read */
		apa_size = 1;
	} else if (size < 0 || size < 4 * 1024 * 1024) {
		vhdd_log(KERN_ERR "vhdd: %s: bad size %Ld\n", vhdd_path,
		       (long long)size);
		goto bad;
	}
	if ((size >> 9) > 0xffffffffULL) {
		vhdd_log(KERN_WARNING "vhdd: using the first 2 TiB of %s\n",
		       vhdd_path);
		size = 0xffffffffULL << 9;
	}
	vhdd_capacity = (unsigned long)(size >> 9);
	parts = vhdd_check_apa();
	if (parts < 0)
		goto bad;
	if (apa_size)
		vhdd_capacity = vhdd_apa_end;
	vhdd_log(KERN_INFO "vhdd: %s: %lu sectors (%lu MiB), %d APA "
	       "headers\n", vhdd_path, vhdd_capacity,
	       vhdd_capacity >> 11, parts);
	vhdd_bench();
	return 0;
bad:
	vhdd_usb_active = 0;
	fx_lock();
	fx_close(fd);
	fx_unlock();
	vhdd_fd = -1;
	vhdd_pos = -1;
	return -EINVAL;
}

/* --- requests -------------------------------------------------------- */

/* Copy @n bytes between the stage and the buffer heads at (*bhp, *offp) */
static void vhdd_copy(struct buffer_head **bhp, unsigned int *offp,
			u8 *stage, unsigned int n, int to_stage)
{
	struct buffer_head *bh = *bhp;
	unsigned int off = *offp, len;

	while (n && bh) {
		len = bh->b_size - off;
		if (len > n)
			len = n;
		if (to_stage)
			memcpy(stage, bh->b_data + off, len);
		else
			memcpy(bh->b_data + off, stage, len);
		stage += len;
		n -= len;
		off += len;
		if (off == bh->b_size) {
			bh = bh->b_reqnext;
			off = 0;
		}
	}
	*bhp = bh;
	*offp = off;
}

static int vhdd_transfer_once(struct request *req)
{
	struct buffer_head *bh = req->bh;
	unsigned int off = 0, n;
	unsigned long left = req->nr_sectors << 9;
	loff_t pos = (loff_t)req->sector << 9;
	int write = req->cmd == WRITE, rv = 0, done;

	if (req->sector + req->nr_sectors > vhdd_capacity ||
	    req->sector + req->nr_sectors < req->sector)
		return -EIO;
	fx_lock();
	if (vhdd_fd < 0) {
		rv = -EIO;
		goto out;
	}
	if (pos != vhdd_pos) {
		if (vhdd_seek(vhdd_fd, pos, VHDD_SEEK_SET) != pos) {
			vhdd_pos = -1;
			rv = -EIO;
			goto out;
		}
		vhdd_pos = pos;
		st_seeks++;
	}
	while (left) {
		n = left > FX_IOBUF ? FX_IOBUF : left;
		if (write) {
			vhdd_copy(&bh, &off, vhdd_stage, n, 1);
			rv = fx_write(vhdd_fd, vhdd_stage, n);
			if (rv != n) {
				vhdd_pos = -1;
				rv = rv < 0 ? rv : -EIO;
				goto out;
			}
			vhdd_pos += n;
		} else {
			for (done = 0; done < n; done += rv) {
				rv = fx_read(vhdd_fd, vhdd_stage + done,
					     n - done);
				if (rv <= 0) {
					vhdd_pos = -1;
					rv = rv < 0 ? rv : -EIO;
					goto out;
				}
				vhdd_pos += rv;
			}
			vhdd_copy(&bh, &off, vhdd_stage, n, 0);
		}
		left -= n;
	}
	rv = 0;
out:
	fx_unlock();
	return rv;
}

/*
 * A single MMCE command can fail (SIO2 timeout, a card busy with another
 * command, e.g. one it does not know).  One failed request used to kill
 * ext3 on the image and with it bn, so try again a few times.
 */
#define VHDD_TRIES	5

static int vhdd_transfer(struct request *req)
{
	int i, rv;

	for (i = 0; ; i++) {
		rv = vhdd_transfer_once(req);
		if (!rv || i + 1 >= VHDD_TRIES)
			break;
		st_retries++;
		if (st_retries <= 20)
			vhdd_log(KERN_WARNING "vhdd: %s of %lu sectors at %lu "
			       "failed (%d), retry %d\n",
			       req->cmd == WRITE ? "write" : "read",
			       req->nr_sectors, req->sector, rv, i + 1);
		set_current_state(TASK_UNINTERRUPTIBLE);
		schedule_timeout(HZ / 5 * (i + 1));
	}
	return rv;
}

/* Called with io_request_lock held: the thread takes the requests */
static void vhdd_request(request_queue_t *q)
{
	wake_up(&vhdd_wait);
}

static int vhdd_thread(void *unused)
{
	request_queue_t *q = BLK_DEFAULT_QUEUE(MAJOR_NR);
	struct request *req;
	struct buffer_head *bh;
	unsigned long t;
	int rv;

	daemonize();
	exit_files(current);
	strcpy(current->comm, "vhdd");
	spin_lock_irq(&current->sigmask_lock);
	sigfillset(&current->blocked);
	flush_signals(current);
	spin_unlock_irq(&current->sigmask_lock);
	current->flags |= PF_NOIO;

	for (;;) {
		spin_lock_irq(&io_request_lock);
		while (list_empty(&q->queue_head)) {
			spin_unlock_irq(&io_request_lock);
			wait_event(vhdd_wait, !list_empty(&q->queue_head));
			spin_lock_irq(&io_request_lock);
		}
		req = blkdev_entry_next_request(&q->queue_head);
		blkdev_dequeue_request(req);
		spin_unlock_irq(&io_request_lock);

		t = jiffies;
		rv = vhdd_transfer(req);
		st_busy += jiffies - t;
		if (req->cmd == WRITE) {
			st_writes++;
			st_wsect += req->nr_sectors;
		} else {
			st_reads++;
			st_rsect += req->nr_sectors;
		}
		if (rv) {
			st_errors++;
			if (st_errors <= 20)
				vhdd_log(KERN_ERR "vhdd: %s of %lu sectors at "
				       "%lu failed (%d)\n",
				       req->cmd == WRITE ? "write" : "read",
				       req->nr_sectors, req->sector, rv);
		}
		while ((bh = req->bh) != NULL) {
			req->bh = bh->b_reqnext;
			bh->b_reqnext = NULL;
			bh->b_end_io(bh, rv == 0);
		}
		spin_lock_irq(&io_request_lock);
		end_that_request_last(req);
		spin_unlock_irq(&io_request_lock);
	}
	return 0;
}

/* --- block device ---------------------------------------------------- */

static int vhdd_bdopen(struct inode *inode, struct file *file)
{
	int minor = MINOR(inode->i_rdev);

	if (minor >= VHDD_MINORS)
		return -ENXIO;
	if (minor && !vhdd_part[minor].nr_sects)
		return -ENXIO;
	vhdd_usage[minor]++;
	return 0;
}

static int vhdd_bdrelease(struct inode *inode, struct file *file)
{
	int minor = MINOR(inode->i_rdev);

	if (minor < VHDD_MINORS && vhdd_usage[minor] > 0)
		vhdd_usage[minor]--;
	return 0;
}

/*
 * BLKRRPART, as ide_revalidate_disk() does it: partitions in use keep
 * working (the APA parser gives them the same numbers again) and only
 * the unused ones are invalidated.  bn and pfsd call it after creating
 * an APA partition.
 */
static int vhdd_revalidate(void)
{
	unsigned long old_start[VHDD_MINORS], old_nr[VHDD_MINORS];
	int p;

	if (down_trylock(&vhdd_reval_sem))
		return -EBUSY;
	down(&vhdd_part_sem);
	for (p = 1; p < VHDD_MINORS; p++) {
		old_start[p] = old_nr[p] = 0;
		if (vhdd_part[p].nr_sects) {
			if (vhdd_usage[p]) {
				old_start[p] = vhdd_part[p].start_sect;
				old_nr[p] = vhdd_part[p].nr_sects;
			} else
				invalidate_device(MKDEV(MAJOR_NR, p), 1);
		}
		vhdd_part[p].start_sect = 0;
		vhdd_part[p].nr_sects = 0;
		vhdd_part[p].nr_segs = 1;
		if (vhdd_part[p].seg)
			kfree(vhdd_part[p].seg);
		vhdd_part[p].seg = NULL;
		vhdd_part[p].hash_unit = 0;
		if (vhdd_part[p].hash)
			kfree(vhdd_part[p].hash);
		vhdd_part[p].hash = NULL;
	}
	grok_partitions(&vhdd_gendisk, 0, VHDD_MINORS, vhdd_capacity);
	up(&vhdd_part_sem);
	for (p = 1; p < VHDD_MINORS; p++)
		if (old_nr[p] && (vhdd_part[p].start_sect != old_start[p] ||
				  vhdd_part[p].nr_sects != old_nr[p]))
			printk(KERN_WARNING "hda%d: Device is in use! Data in "
			       "the partition may be corrupt.\n", p);
	up(&vhdd_reval_sem);
	return 0;
}

static int vhdd_ioctl(struct inode *inode, struct file *file,
			unsigned int cmd, unsigned long arg)
{
	int minor = MINOR(inode->i_rdev);
	struct hd_geometry geo;
	unsigned long nr;

	if (minor >= VHDD_MINORS)
		return -ENXIO;
	nr = vhdd_part[minor].nr_sects;
	switch (cmd) {
	case BLKGETSIZE:
		return put_user(nr, (unsigned long *)arg);
	case BLKGETSIZE64:
		return put_user((u64)nr << 9, (u64 *)arg);
	case HDIO_GETGEO:
		if (!arg)
			return -EINVAL;
		geo.heads = 16;
		geo.sectors = 63;
		geo.cylinders = vhdd_capacity / (16 * 63);
		geo.start = vhdd_part[minor].start_sect;
		return copy_to_user((void *)arg, &geo, sizeof(geo)) ?
			-EFAULT : 0;
	case BLKRRPART:
		if (!capable(CAP_SYS_ADMIN))
			return -EACCES;
		return vhdd_revalidate();
	case HDIO_DRIVE_CMD:
		/* hdparm -y/-S/-f and the like: nothing to spin down */
		if (!capable(CAP_SYS_ADMIN) || !capable(CAP_SYS_RAWIO))
			return -EACCES;
		return 0;
	case BLKFLSBUF:
	case BLKROSET:
	case BLKROGET:
	case BLKRASET:
	case BLKRAGET:
	case BLKSSZGET:
	case BLKBSZGET:
	case BLKBSZSET:
	case BLKPG:
	case BLKELVGET:
	case BLKELVSET:
		return blk_ioctl(inode->i_rdev, cmd, arg);
	}
	if (st_unknown_ioctls++ < 16)
		vhdd_log(KERN_INFO "vhdd: unsupported ioctl 0x%x on hda%d "
		       "from %s\n", cmd, minor, current->comm);
	return -EINVAL;
}

static struct block_device_operations vhdd_fops = {
	open:		vhdd_bdopen,
	release:	vhdd_bdrelease,
	ioctl:		vhdd_ioctl,
};

static int vhdd_proc(char *page, char **start, off_t off, int count,
		       int *eof, void *data)
{
	int len;

	len = sprintf(page,
		"image\t%s\nsectors\t%lu\nreads\t%lu\nread_sectors\t%lu\n"
		"writes\t%lu\nwrite_sectors\t%lu\nseeks\t%lu\nerrors\t%lu\n"
		"retries\t%lu\nbusy_ms\t%lu\nopen\t%s\n",
		vhdd_name, vhdd_capacity, st_reads, st_rsect, st_writes,
		st_wsect, st_seeks, st_errors, st_retries, st_busy * 1000 / HZ,
		vhdd_fd >= 0 ? "yes" : "no (closed for reboot)");
	if (off >= len) {
		*eof = 1;
		return 0;
	}
	*start = page + off;
	len -= off;
	if (len > count)
		len = count;
	else
		*eof = 1;
	return len;
}

/*
 * Close the image before a reboot, power-off or native launch, so the
 * MMCE firmware writes back everything it holds for the file.  Dirty
 * buffers go first; a write after this point fails.
 */
static int vhdd_reboot(struct notifier_block *nb, unsigned long code,
			 void *unused)
{
	if (code != SYS_RESTART && code != SYS_HALT && code != SYS_POWER_OFF)
		return NOTIFY_DONE;
	fsync_dev(0);		/* all devices, waits for the I/O */
	fx_lock();
	if (vhdd_fd >= 0) {
		fx_close(vhdd_fd);
		vhdd_fd = -1;
		vhdd_pos = -1;
		vhdd_log(KERN_INFO "vhdd: %s closed\n", vhdd_path);
	}
	fx_unlock();
	return NOTIFY_DONE;
}

static struct notifier_block vhdd_notifier = {
	notifier_call:	vhdd_reboot,
};

/*
 * "root=/dev/mmce" also asks for the image.  Sony's loader rejects a root
 * string that starts with "/dev/hd" and is longer than 10 characters
 * (BB.ELF 0x1000ca8), so "/dev/hda1 mmce" cannot be passed that way; a
 * root outside /dev/hd* is not checked at all.  The root is then
 * /dev/hda1, from the image or, without one, from the internal HDD.
 */
static int __init vhdd_root_wanted(void)
{
	extern char saved_command_line[];
	extern char root_device_name[];
	char *p = saved_command_line;

	while ((p = strstr(p, "root=/dev/mmce")) != NULL) {
		if (p == saved_command_line || p[-1] == ' ') {
			ROOT_DEV = MKDEV(MAJOR_NR, 1);
			strcpy(root_device_name, "hda1");
			return 1;
		}
		p++;
	}
	p = saved_command_line;
	while ((p = strstr(p, "root=/dev/mx4sio")) != NULL) {
		if (p == saved_command_line || p[-1] == ' ') {
			vhdd_mx4sio_wanted = 1;
			ROOT_DEV = MKDEV(MAJOR_NR, 1);
			strcpy(root_device_name, "hda1");
			return 1;
		}
		p++;
	}
	p = saved_command_line;
	while ((p = strstr(p, "root=/dev/usb")) != NULL) {
		if (p == saved_command_line || p[-1] == ' ') {
			vhdd_usb_wanted = 1;
			ROOT_DEV = MKDEV(MAJOR_NR, 1);
			strcpy(root_device_name, "hda1");
			return 1;
		}
		p++;
	}
	return 0;
}

/* Called by blk_dev_init() before ide_init() */
int __init vhdd_init(void)
{
	request_queue_t *q;
	int i, rv;

	if (vhdd_root_wanted())
		vhdd_wanted = 1;
	if (!vhdd_wanted) {
		/* "mmcecon" while booting from the HDD (GameStar, debugging) */
		if (mmcecon_wanted(0) && !fx_init() && !vhdd_prepare_fileio())
			mmcecon_init(0, vhdd_load_mmceman);
		return 0;
	}
	if (!vhdd_mx4sio_wanted && strncmp(vhdd_param, "mx4sio", 6) == 0)
		vhdd_mx4sio_wanted = 1;
	vhdd_log(KERN_INFO "vhdd: looking for the disk image on %s\n",
	       vhdd_usb_wanted ? "USB" : vhdd_mx4sio_wanted ? "the MX4SIO" :
	       "the MMCE");
	rv = fx_init();		/* normally done by init_mmcefs() */
	if (rv)
		return rv;
	vhdd_stage = kmalloc(FX_IOBUF, GFP_KERNEL);
	if (!vhdd_stage)
		return -ENOMEM;
	rv = vhdd_prepare_fileio();
	if (!rv) {
		if (!vhdd_usb_wanted && !vhdd_mx4sio_wanted)
			mmcecon_init(1, vhdd_load_mmceman);
		else if (mmcecon_wanted(0))
			mmcecon_init(0, vhdd_load_mmceman);
	}
	if (rv || (rv = vhdd_find_image())) {
		vhdd_log(KERN_ERR "vhdd: no usable disk image, using the "
		       "internal HDD\n");
		goto fail;
	}

	rv = register_blkdev(MAJOR_NR, "vhdd", &vhdd_fops);
	if (rv) {
		vhdd_log(KERN_ERR "vhdd: major %d is taken (%d)\n", MAJOR_NR,
		       rv);
		goto fail_close;
	}
	for (i = 0; i < VHDD_MINORS; i++) {
		vhdd_blksizes[i] = BLOCK_SIZE;
		vhdd_hardsect[i] = 512;
		vhdd_maxsect[i] = VHDD_MAX_SECT;
		vhdd_part[i].nr_segs = 1;
	}
	blksize_size[MAJOR_NR] = vhdd_blksizes;
	hardsect_size[MAJOR_NR] = vhdd_hardsect;
	max_sectors[MAJOR_NR] = vhdd_maxsect;
	read_ahead[MAJOR_NR] = 128;
	q = BLK_DEFAULT_QUEUE(MAJOR_NR);
	blk_init_queue(q, vhdd_request);
	blk_queue_headactive(q, 0);

	vhdd_gendisk.major = MAJOR_NR;
	vhdd_gendisk.major_name = "hd";
	vhdd_gendisk.minor_shift = VHDD_SHIFT;
	vhdd_gendisk.max_p = VHDD_MINORS;
	vhdd_gendisk.part = vhdd_part;
	vhdd_gendisk.sizes = vhdd_sizes;
	vhdd_gendisk.nr_real = 1;
	vhdd_gendisk.fops = &vhdd_fops;
	vhdd_gendisk.part_sem = &vhdd_part_sem;
	add_gendisk(&vhdd_gendisk);
	blk_dev[MAJOR_NR].gd = &vhdd_gendisk;

	rv = kernel_thread(vhdd_thread, NULL, CLONE_FS | CLONE_FILES |
			   CLONE_SIGHAND);
	if (rv < 0) {
		vhdd_log(KERN_ERR "vhdd: no I/O thread (%d)\n", rv);
		del_gendisk(&vhdd_gendisk);
		blk_dev[MAJOR_NR].gd = NULL;
		blk_cleanup_queue(q);
		blksize_size[MAJOR_NR] = NULL;
		hardsect_size[MAJOR_NR] = NULL;
		max_sectors[MAJOR_NR] = NULL;
		unregister_blkdev(MAJOR_NR, "vhdd");
		goto fail_close;
	}
	register_disk(&vhdd_gendisk, MKDEV(MAJOR_NR, 0), VHDD_MINORS,
		      &vhdd_fops, vhdd_capacity);
	register_reboot_notifier(&vhdd_notifier);
	create_proc_read_entry("vhdd", 0, NULL, vhdd_proc, NULL);
	/* the old name, read by bn and OTA scripts of 001-002-003 */
	create_proc_read_entry("mmcehd", 0, NULL, vhdd_proc, NULL);
	/* game.bnx and the scripts: the MX4SIO, not an MMCE, has slot 2 */
	if (vhdd_mx4sio_active)
		create_proc_read_entry("mx4sio", 0, NULL, vhdd_proc, NULL);
	vhdd_registered = 1;
	vhdd_log(KERN_INFO "vhdd: %s is /dev/hda; the internal HDD, if any, "
	       "is /dev/hdc\n", vhdd_name);
	return 0;

fail_close:
	fx_lock();
	fx_close(vhdd_fd);
	fx_unlock();
	vhdd_fd = -1;
	vhdd_pos = -1;
fail:
	kfree(vhdd_stage);
	vhdd_stage = NULL;
	return rv;
}

#endif /* !MODULE */
