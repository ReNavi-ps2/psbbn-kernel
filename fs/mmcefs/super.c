/*
 *  linux/fs/mmcefs/super.c
 *
 *  MMCE SD card filesystem: mounting, IOP module loading and inodes.
 *
 *  This file is subject to the terms and conditions of the GNU General
 *  Public License Version 2. See the file "COPYING" in the main
 *  directory of this archive for more details.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/pagemap.h>
#include <linux/errno.h>
#include <asm/semaphore.h>
#include <asm/ps2/loadfile.h>

#include "mmcefs.h"

extern struct timezone sys_tz;

/* Directory with iomanX.irx, fileXio.irx and mmceman.irx */
static char *irx_dir = "/lib/modules/irx";
MODULE_PARM(irx_dir, "s");
MODULE_PARM_DESC(irx_dir, "directory holding iomanX.irx, fileXio.irx and mmceman.irx");
static char *irx_iop = "mc0:/LINUXIRX";
MODULE_PARM(irx_iop, "s");
MODULE_PARM_DESC(irx_iop, "IOP path of the same files, for IOPs that cannot load from memory");

static DECLARE_MUTEX(mmcefs_load_sem);

/*
 * Build "mmceN:/dir/name" for @dentry, which may be negative.  Returns a
 * kmalloc'ed string or an ERR_PTR.  Called without fx_lock().
 */
char *mmcefs_build_path(struct dentry *dentry)
{
	struct mmcefs_sb_info *sbi = MMCEFS_SB(dentry->d_sb);
	struct dentry *d;
	char *buf, *p;
	int len, err = 0;

	buf = kmalloc(MMCEFS_PATH_MAX, GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);
	p = buf + MMCEFS_PATH_MAX;
	*--p = 0;
	spin_lock(&dcache_lock);
	for (d = dentry; !IS_ROOT(d); d = d->d_parent) {
		len = d->d_name.len;
		if (p - buf < len + 1 + 8) {
			err = -ENAMETOOLONG;
			break;
		}
		p -= len;
		memcpy(p, d->d_name.name, len);
		*--p = '/';
	}
	spin_unlock(&dcache_lock);
	if (err) {
		kfree(buf);
		return ERR_PTR(err);
	}
	if (!*p)
		*--p = '/';		/* the root directory */
	p -= strlen(sbi->dev);
	memcpy(p, sbi->dev, strlen(sbi->dev));
	memmove(buf, p, buf + MMCEFS_PATH_MAX - p);
	return buf;
}

void mmcefs_put_path(char *path)
{
	kfree(path);
}

/* iox time: -, sec, min, hour, day, month, year (LE16); local time */
time_t mmcefs_time(const u8 *t)
{
	static const int mdays[] =
		{ 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
	int year = t[6] | (t[7] << 8), month = t[5], day = t[4];
	long days;

	if (year < 1970 || year > 2037 || month < 1 || month > 12 ||
	    day < 1 || day > 31)
		return 0;
	days = (year - 1970) * 365L + (year - 1969) / 4 + mdays[month - 1] +
		day - 1;
	if (month > 2 && (year % 4) == 0)
		days++;
	return days * 86400 + t[3] * 3600 + t[2] * 60 + t[1] +
		sys_tz.tz_minuteswest * 60;
}

void mmcefs_set_blocks(struct inode *inode)
{
	inode->i_blocks = (inode->i_size + 511) >> 9;
}

/* Make an inode for @st, or for the root directory.  No fx_lock(). */
struct inode *mmcefs_build_inode(struct super_block *sb,
				 const struct fx_stat *st, int root)
{
	struct mmcefs_sb_info *sbi = MMCEFS_SB(sb);
	struct mmcefs_inode_info *mi;
	struct inode *inode;

	inode = new_inode(sb);
	if (!inode)
		return NULL;
	mi = kmalloc(sizeof(*mi), GFP_KERNEL);
	if (!mi) {
		iput(inode);
		return NULL;
	}
	mi->fd = -1;
	mi->fd_write = 0;
	mi->openers = 0;
	mi->dead = 0;
	inode->u.generic_ip = mi;

	inode->i_ino = root ? MMCEFS_ROOT_INO : iunique(sb, MMCEFS_ROOT_INO);
	inode->i_uid = sbi->uid;
	inode->i_gid = sbi->gid;
	inode->i_nlink = 1;
	inode->i_blksize = PAGE_CACHE_SIZE;
	if (root || (st->mode & FX_S_IFMT) == FX_S_IFDIR) {
		inode->i_mode = S_IFDIR | (S_IRWXUGO & ~sbi->dmask);
		inode->i_size = 0;
		inode->i_op = &mmcefs_dir_inode_operations;
		inode->i_fop = &mmcefs_dir_operations;
	} else {
		inode->i_mode = S_IFREG | (S_IRWXUGO & ~sbi->fmask);
		inode->i_size = ((loff_t)st->hisize << 32) | st->size;
		inode->i_op = &mmcefs_file_inode_operations;
		inode->i_fop = &mmcefs_file_operations;
		inode->i_data.a_ops = &mmcefs_aops;
	}
	inode->i_mtime = root ? 0 : mmcefs_time(st->mtime);
	inode->i_atime = inode->i_ctime = inode->i_mtime;
	mmcefs_set_blocks(inode);
	insert_inode_hash(inode);	/* for writeback of dirty inodes */
	return inode;
}

static void mmcefs_clear_inode(struct inode *inode)
{
	struct mmcefs_inode_info *mi = MMCEFS_I(inode);

	if (!mi)
		return;
	mmcefs_fd_close(inode);
	kfree(mi);
	inode->u.generic_ip = NULL;
}

static void mmcefs_put_super(struct super_block *sb)
{
	kfree(sb->u.generic_sbp);
	sb->u.generic_sbp = NULL;
}

#define MMCEFS_FREE_TTL		(5 * HZ)	/* reuse a result this long */
#define MMCEFS_FREE_POLLS	50		/* busy answers, ~10 s */

/*
 * Ask the card for its size and free space (devctl GETFREE, new in the
 * MMCE FS protocol).  The first query on a big FAT32 card can take
 * seconds: the card counts free clusters in the background and answers
 * busy.  fx_lock() stays held while we ask again, because any other MMCE
 * command would block the card until the count is done and time out.
 * Firmware without the command (older SD2PSX, MemCard PRO2) fails the
 * devctl; then statfs reports zeros as before and asks again later.
 */
/*
 * Firmware without GETFREE (stock SD2PSX) left the card unable to answer the
 * next command, and a failed read of the boot image took down ext3 and bn.
 * mmceman.irx now sends it only to cards whose PING lists it and fails the
 * devctl otherwise, so it is on by default; "nommcefree" turns it off.
 */
static int mmcefs_getfree = 1;

static int __init mmcefs_getfree_setup(char *str)
{
	mmcefs_getfree = 0;
	return 1;
}
__setup("nommcefree", mmcefs_getfree_setup);

static void mmcefs_update_free(struct super_block *sb)
{
	struct mmcefs_sb_info *sbi = MMCEFS_SB(sb);
	struct fx_free_space fs;
	char dev[8];
	int i, rv, shift;

	if (sbi->free_state > 0 &&
	    time_before(jiffies, sbi->free_time + MMCEFS_FREE_TTL))
		return;
	/*
	 * Firmware that does not know GETFREE answered with an error once:
	 * never ask again on this mount.  An unknown command leaves some cards
	 * unable to answer the next one, which broke reads of the boot image.
	 */
	if (!mmcefs_getfree || sbi->free_state < 0)
		return;

	strcpy(dev, sbi->dev);
	for (i = 0; ; i++) {
		rv = fx_devctl(dev, MMCE_DEVCTL_GETFREE, NULL, 0, &fs,
			       sizeof(fs));
		if (rv != -EAGAIN || i >= MMCEFS_FREE_POLLS)
			break;
		set_current_state(TASK_UNINTERRUPTIBLE);
		schedule_timeout(HZ / 10);
	}
	sbi->free_time = jiffies;
	if (rv == -EAGAIN)
		return;			/* still counting: ask on the next call */
	if (rv < 0) {
		if (sbi->free_state >= 0)
			printk(KERN_INFO "mmcefs: %s: no free space info "
			       "from the card (%d)\n", dev, rv);
		sbi->free_state = -1;
		return;
	}

	/* blocks must fit in a long: grow the block size if needed */
	shift = 9;
	while (shift < 30 && (1U << shift) < fs.cluster_size)
		shift++;
	while (shift < 30 && (fs.total_hi >> shift ||
	       ((fs.total_hi << (32 - shift)) | (fs.total_lo >> shift)) >
	       0x7fffffffU))
		shift++;
	sbi->f_bsize = 1L << shift;
	sbi->f_blocks = (long)((fs.total_hi << (32 - shift)) |
			       (fs.total_lo >> shift));
	sbi->f_bfree = (long)((fs.free_hi << (32 - shift)) |
			      (fs.free_lo >> shift));
	if (sbi->f_bfree > sbi->f_blocks)
		sbi->f_bfree = sbi->f_blocks;
	sbi->free_state = 1;
}

static int mmcefs_statfs(struct super_block *sb, struct statfs *buf)
{
	struct mmcefs_sb_info *sbi = MMCEFS_SB(sb);

	buf->f_type = MMCEFS_SUPER_MAGIC;
	buf->f_bsize = 512;
	buf->f_namelen = MMCEFS_NAME_MAX;

	fx_lock();
	mmcefs_update_free(sb);
	if (sbi->free_state > 0) {
		buf->f_bsize = sbi->f_bsize;
		buf->f_blocks = sbi->f_blocks;
		buf->f_bfree = sbi->f_bfree;
		buf->f_bavail = sbi->f_bfree;
	}
	fx_unlock();
	return 0;
}

static struct super_operations mmcefs_sops = {
	put_inode:	force_delete,
	clear_inode:	mmcefs_clear_inode,
	put_super:	mmcefs_put_super,
	statfs:		mmcefs_statfs,
};

/* Read @name from irx_dir and start it on the IOP */
/* Send irx_dir/name to the IOP from EE memory */
static int mmcefs_load_irx_file(const char *name, char *path, int *modres)
{
	struct file *f;
	char *image;
	loff_t size;
	int rv;

	sprintf(path, "%s/%s", irx_dir, name);
	f = filp_open(path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);
	size = f->f_dentry->d_inode->i_size;
	if (size <= 0 || size > 1024 * 1024) {
		filp_close(f, NULL);
		return -EINVAL;
	}
	image = vmalloc(size);
	if (!image) {
		filp_close(f, NULL);
		return -ENOMEM;
	}
	rv = kernel_read(f, 0, image, size);
	filp_close(f, NULL);
	if (rv == size)
		rv = ps2_load_module_buffer(image, size, NULL, 0, modres);
	else if (rv >= 0)
		rv = -EIO;
	vfree(image);
	return rv;
}

/*
 * Load an IOP module: from irx_dir through EE memory, or, once the IOP has
 * refused that (PSBBN's LOADFILE cannot load from memory) or irx_dir lacks
 * the files, from irx_iop, a directory the IOP reads itself (by default on
 * the memory card).
 */
static int mmcefs_load_irx(const char *name)
{
	char path[256];
	int rv = -ENOSYS, modres = -1;

	if (strlen(irx_dir) + strlen(name) + 2 > sizeof(path) ||
	    strlen(irx_iop) + strlen(name) + 2 > sizeof(path))
		return -ENAMETOOLONG;

	rv = mmcefs_load_irx_file(name, path, &modres);
	if (rv == -ENOSYS || rv == -ENOENT) {
		printk(KERN_INFO "mmcefs: %s; loading modules from "
		       "%s\n", rv == -ENOSYS ? "the IOP cannot load "
		       "modules from memory" : "no IRX files in irx_dir",
		       irx_iop);
		sprintf(path, "%s/%s", irx_iop, name);
		rv = ps2_load_module(path, NULL, 0, &modres);
	}
	if (rv < 0)
		printk(KERN_ERR "mmcefs: loading %s failed (%d)\n", path, rv);
	else if (modres == 1)
		printk(KERN_WARNING "mmcefs: %s did not stay resident\n", path);
	else
		printk(KERN_INFO "mmcefs: loaded %s (IOP module %d)\n", path, rv);
	return rv < 0 ? rv : 0;
}

/*
 * Make sure fileXio is serving and the "mmceN:" device exists, loading
 * the IOP modules that are missing.  Called without fx_lock() (it reads
 * files), then probes with it.
 */
static int mmcefs_prepare_iop(struct mmcefs_sb_info *sbi, int load)
{
	char dev[8];
	int usb = sbi->dev[0] == 'u';
	int rv;

	sprintf(dev, "%s/", sbi->dev);
	down(&mmcefs_load_sem);
	fx_lock();
	rv = fx_bind();
	fx_unlock();
	if (rv == -ENODEV && load) {
		/* iomanX.irx may already be resident; fileXio decides */
		mmcefs_load_irx("iomanX.irx");
		mmcefs_load_irx("fileXio.irx");
		fx_lock();
		rv = fx_bind();
		fx_unlock();
	}
	if (rv) {
		printk(KERN_ERR "mmcefs: fileXio RPC service not available "
		       "(%d)\n", rv);
		goto out;
	}

	fx_lock();
	rv = fx_dopen(dev);
	if (rv >= 0)
		fx_dclose(rv);
	fx_unlock();
	if (rv == -ENODEV && usb) {
		/* bdmfs_fatfs of ps2sdk registers the drive as "massN:" */
		sprintf(sbi->dev, "mass%c:", sbi->dev[3]);
		sprintf(dev, "%s/", sbi->dev);
		fx_lock();
		rv = fx_dopen(dev);
		if (rv >= 0)
			fx_dclose(rv);
		fx_unlock();
	}
	if (rv == -ENODEV && load && !usb && !sbi->mx4sio &&
	    vhdd_mx4sio_active) {
		/* the same SIO2 port as the MX4SIO the system runs from */
		printk(KERN_ERR "mmcefs: not loading mmceman.irx: the system "
		       "runs from an MX4SIO (mount with -o mx4sio)\n");
		rv = -EBUSY;
		goto out;
	}
	if (rv == -ENODEV && load && !usb && !sbi->mx4sio) {
		mmcefs_load_irx("mmceman.irx");
		fx_lock();
		rv = fx_dopen(dev);
		if (rv >= 0)
			fx_dclose(rv);
		fx_unlock();
	}
	if (rv == -ENODEV && sbi->mx4sio)
		printk(KERN_ERR "mmcefs: no MX4SIO: its IOP driver is loaded "
		       "only when booting from an MX4SIO disk image "
		       "(root=/dev/mx4sio)\n");
	else if (rv == -ENODEV && usb)
		printk(KERN_ERR "mmcefs: no %s device: the USB drivers of the "
		       "IOP are loaded only when booting from a USB disk image "
		       "(root=/dev/usb)\n",
		       dev);
	else if (rv == -ENODEV)
		printk(KERN_ERR "mmcefs: no %s device: is mmceman.irx loaded "
		       "and an MMCE in slot %d?\n", dev, sbi->slot + 1);
	else if (rv < 0)
		printk(KERN_ERR "mmcefs: cannot open %s (%d)\n", dev, rv);
out:
	up(&mmcefs_load_sem);
	return rv < 0 ? rv : 0;
}

static int mmcefs_parse_options(char *options, struct mmcefs_sb_info *sbi,
				int *load)
{
	char *next, *value, *end;
	unsigned long val;

	while (options && *options) {
		next = strchr(options, ',');
		if (next)
			*next++ = 0;
		value = strchr(options, '=');
		if (value)
			*value++ = 0;
		if (!strcmp(options, "noload")) {
			*load = 0;
		} else if (!strcmp(options, "usb")) {
			/* "usb" or "usb=N": USB drive N (usbN:) through the
			   IOP (usbmass_bd + bdmfs_fatfs, whose device is
			   "massN:"), loaded by vhdd for a disk image on USB
			   (root=/dev/usb), when Linux has no USB of its own */
			val = 0;
			if (value && *value) {
				val = simple_strtoul(value, &end, 0);
				if (*end || val > 9)
					goto bad;
			}
			sprintf(sbi->dev, "usb%lu:", val);
		} else if (!strcmp(options, "mx4sio")) {
			/* the SD card of the MX4SIO through the IOP
			   (mx4sio_bd + bdmfs_fatfs), loaded by vhdd for a
			   disk image on it (root=/dev/mx4sio); USB is not
			   on the IOP then, so the card is "mass0:" */
			strcpy(sbi->dev, "mass0:");
			sbi->mx4sio = 1;
		} else if (!strcmp(options, "slot") || !strcmp(options, "uid") ||
			   !strcmp(options, "gid") || !strcmp(options, "umask") ||
			   !strcmp(options, "fmask") ||
			   !strcmp(options, "dmask")) {
			if (!value || !*value)
				goto bad;
			val = simple_strtoul(value, &end, options[1] == 'm' ||
					     options[0] == 'f' ||
					     options[0] == 'd' ? 8 : 0);
			if (*end)
				goto bad;
			if (!strcmp(options, "slot")) {
				if (val > 1)
					goto bad;
				sbi->slot = val;
			} else if (!strcmp(options, "uid"))
				sbi->uid = val;
			else if (!strcmp(options, "gid"))
				sbi->gid = val;
			else if (!strcmp(options, "fmask"))
				sbi->fmask = val & S_IRWXUGO;
			else if (!strcmp(options, "dmask"))
				sbi->dmask = val & S_IRWXUGO;
			else
				sbi->fmask = sbi->dmask = val & S_IRWXUGO;
		} else {
			printk(KERN_ERR "mmcefs: unknown mount option %s\n",
			       options);
			return -EINVAL;
		}
		options = next;
	}
	return 0;
bad:
	printk(KERN_ERR "mmcefs: bad value for mount option %s\n", options);
	return -EINVAL;
}

static struct super_block *mmcefs_read_super(struct super_block *sb,
					     void *data, int silent)
{
	struct mmcefs_sb_info *sbi;
	struct inode *root;
	int load = 1;

	sbi = kmalloc(sizeof(*sbi), GFP_KERNEL);
	if (!sbi)
		return NULL;
	memset(sbi, 0, sizeof(*sbi));
	sbi->uid = current->uid;
	sbi->gid = current->gid;
	sbi->fmask = sbi->dmask = current->fs->umask;
	sb->u.generic_sbp = sbi;
	if (mmcefs_parse_options((char *)data, sbi, &load))
		goto out;
	if (!sbi->dev[0])
		sprintf(sbi->dev, "mmce%d:", sbi->slot);
	else
		sbi->free_state = -1;	/* GETFREE is an MMCE command */
	if (mmcefs_prepare_iop(sbi, load))
		goto out;

	sb->s_blocksize = 512;
	sb->s_blocksize_bits = 9;
	sb->s_magic = MMCEFS_SUPER_MAGIC;
	sb->s_op = &mmcefs_sops;
	sb->s_maxbytes = ((u64)PAGE_CACHE_SIZE << (BITS_PER_LONG - 1)) - 1;
	root = mmcefs_build_inode(sb, NULL, 1);
	if (!root)
		goto out;
	sb->s_root = d_alloc_root(root);
	if (!sb->s_root) {
		iput(root);
		goto out;
	}
	sb->s_root->d_op = &mmcefs_dentry_ops;
	return sb;
out:
	kfree(sbi);
	sb->u.generic_sbp = NULL;
	return NULL;
}

static DECLARE_FSTYPE(mmcefs_fs_type, "mmcefs", mmcefs_read_super, 0);

static int __init init_mmcefs(void)
{
	int err;

	err = fx_init();
	if (err)
		return err;
	err = register_filesystem(&mmcefs_fs_type);
	if (err)
		fx_exit();
	return err;
}

static void __exit exit_mmcefs(void)
{
	unregister_filesystem(&mmcefs_fs_type);
	fx_exit();
}

EXPORT_NO_SYMBOLS;

module_init(init_mmcefs)
module_exit(exit_mmcefs)

MODULE_DESCRIPTION("MMCE (SD2PSX, MemCard PRO2) SD card filesystem");
MODULE_LICENSE("GPL");
