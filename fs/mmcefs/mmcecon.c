/*
 *  linux/fs/mmcefs/mmcecon.c
 *
 *  Console and tty (/dev/ttyMC0, major 246) on the USB port of an MMCE
 *  (SD2PSX firmware with MMCEMAN_DBG_IO).  For consoles without network
 *  or HDD: kernel messages go to the "PS2 Console" serial port the card
 *  shows to the host, and a getty on ttyMC0 gives a shell back.
 *
 *  Path: ring buffer here -> kmmcecon thread -> fileXio devctl
 *  MMCE_DEVCTL_DBG_IO on "mmceN:" -> mmceman.irx -> SIO2 -> card -> USB.
 *  printk cannot make RPCs (any context, console_sem held), so the console
 *  only fills the ring; the thread empties it.  Messages printed right
 *  before a hang or panic may stay in the ring.
 *
 *  On by default when the root comes from the MMCE image (mmcehd), off
 *  otherwise; "mmcecon" or "mmcecon=<slot>" turns it on (loading the IOP
 *  modules if needed), "nommcecon" off.  Nothing is sent to firmware that
 *  does not report the command in its PING capabilities.
 *
 *  This file is subject to the terms and conditions of the GNU General
 *  Public License Version 2. See the file "COPYING" in the main
 *  directory of this archive for more details.
 */

#include <linux/config.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/sched.h>
#include <linux/string.h>
#include <linux/errno.h>
#include <linux/console.h>
#include <linux/tty.h>
#include <linux/tty_flip.h>
#include <linux/major.h>
#include <linux/spinlock.h>
#include <linux/wait.h>
#include <asm/uaccess.h>
#include <asm/semaphore.h>
#include <asm/hardirq.h>
#include <asm/system.h>

#include "mmcefs.h"

#define MMCECON_MAJOR		246	/* free "PlayStation 2" local major */

/* mmceman.irx devctl codes (include/mmce_cmds.h there) */
#define MMCE_DEVCTL_DBG_IO	0x7001
#define MMCE_DEVCTL_CAPS	0x7002
#define MMCE_CAP_DBG_IO		0x01
#define MMCE_DBG_FLAG_HOST_OPEN	0x01

#define CON_BUF		16384	/* power of two */
#define CON_CHUNK	2048	/* fileXio devctl argument limit */
#define CON_RX		256	/* < TTY_FLIPBUF_SIZE */

#define CON_POLL_OPEN	(HZ / 25)	/* tty open, terminal on the host */
#define CON_POLL_IDLE	HZ		/* tty open, no terminal */
#define CON_POLL_OUT	(HZ / 20)	/* console output waiting */

static int mmcecon_mode;		/* -1 off, 0 auto, 1 on */
static int mmcecon_slot = -1;
static char mmcecon_dev[8];

static char con_buf[CON_BUF];
static unsigned int con_head, con_tail;	/* free-running, under con_lock */
static spinlock_t con_lock = SPIN_LOCK_UNLOCKED;
static unsigned long con_dropped;
static DECLARE_WAIT_QUEUE_HEAD(con_wait);

static DECLARE_MUTEX(tx_sem);		/* peek..take: thread against mmcecon_sync */
static DECLARE_MUTEX(tty_sem);		/* mmcecon_tty against close */
static struct tty_struct *mmcecon_tty;
static int mmcecon_tty_opens;

static int __init mmcecon_setup(char *s)
{
	if (*s == '=') {
		mmcecon_slot = simple_strtoul(s + 1, NULL, 0) & 1;
		mmcecon_mode = 1;
		return 1;
	}
	if (*s == 0) {
		mmcecon_mode = 1;
		return 1;
	}
	return 0;
}
__setup("mmcecon", mmcecon_setup);

static int __init nommcecon_setup(char *s)
{
	mmcecon_mode = -1;
	return 1;
}
__setup("nommcecon", nommcecon_setup);

/* --- ring ---------------------------------------------------------- */

/* Returns how many bytes went in; @crlf turns \n into \r\n */
static int con_put(const char *s, int count, int crlf)
{
	unsigned long flags;
	int i;

	spin_lock_irqsave(&con_lock, flags);
	for (i = 0; i < count; i++) {
		if (crlf && s[i] == '\n') {
			if (con_head - con_tail >= CON_BUF - 1)
				break;
			con_buf[con_head++ & (CON_BUF - 1)] = '\r';
		}
		if (con_head - con_tail >= CON_BUF)
			break;
		con_buf[con_head++ & (CON_BUF - 1)] = s[i];
	}
	if (i < count && crlf)
		con_dropped += count - i;
	spin_unlock_irqrestore(&con_lock, flags);
	return i;
}

static int con_used(void)
{
	unsigned long flags;
	int n;

	spin_lock_irqsave(&con_lock, flags);
	n = con_head - con_tail;
	spin_unlock_irqrestore(&con_lock, flags);
	return n;
}

/* Copy up to @size waiting bytes without taking them */
static int con_peek(char *dst, int size)
{
	unsigned long flags;
	unsigned int t;
	int n, i;

	spin_lock_irqsave(&con_lock, flags);
	n = con_head - con_tail;
	if (n > size)
		n = size;
	t = con_tail;
	for (i = 0; i < n; i++)
		dst[i] = con_buf[t++ & (CON_BUF - 1)];
	spin_unlock_irqrestore(&con_lock, flags);
	return n;
}

static void con_take(int n)
{
	unsigned long flags;

	spin_lock_irqsave(&con_lock, flags);
	con_tail += n;
	spin_unlock_irqrestore(&con_lock, flags);
}

/* --- console --------------------------------------------------------- */

static void mmcecon_console_write(struct console *co, const char *s,
				  unsigned count)
{
	/* no wake_up here: printk may run under the scheduler's locks */
	con_put(s, count, 1);
}

static kdev_t mmcecon_console_device(struct console *co)
{
	return MKDEV(MMCECON_MAJOR, 0);
}

static struct console mmcecon_console = {
	name:		"ttyMC",
	write:		mmcecon_console_write,
	device:		mmcecon_console_device,
	flags:		CON_PRINTBUFFER,
	index:		0,
};

/* --- tty ----------------------------------------------------------- */

static struct tty_driver mmcecon_driver;
static int mmcecon_refcount;
static struct tty_struct *mmcecon_table[1];
static struct termios *mmcecon_termios[1];
static struct termios *mmcecon_termios_locked[1];

static int mmcecon_open(struct tty_struct *tty, struct file *filp)
{
	down(&tty_sem);
	mmcecon_tty_opens++;
	mmcecon_tty = tty;
	up(&tty_sem);
	wake_up(&con_wait);
	return 0;
}

static void mmcecon_close(struct tty_struct *tty, struct file *filp)
{
	down(&tty_sem);
	if (--mmcecon_tty_opens <= 0) {
		mmcecon_tty_opens = 0;
		mmcecon_tty = NULL;
	}
	up(&tty_sem);
}

static int mmcecon_write(struct tty_struct *tty, int from_user,
			 const unsigned char *buf, int count)
{
	char tmp[128];
	int done = 0, n, put;

	if (!from_user) {
		done = con_put(buf, count, 0);
	} else {
		while (done < count) {
			n = count - done;
			if (n > sizeof(tmp))
				n = sizeof(tmp);
			if (copy_from_user(tmp, buf + done, n))
				return done ? done : -EFAULT;
			put = con_put(tmp, n, 0);
			done += put;
			if (put < n)
				break;
		}
	}
	if (done)
		wake_up(&con_wait);
	return done;
}

static void mmcecon_put_char(struct tty_struct *tty, unsigned char ch)
{
	con_put(&ch, 1, 0);
}

static void mmcecon_flush_chars(struct tty_struct *tty)
{
	wake_up(&con_wait);
}

static int mmcecon_write_room(struct tty_struct *tty)
{
	return CON_BUF - con_used();
}

static int mmcecon_chars_in_buffer(struct tty_struct *tty)
{
	return con_used();
}

static void __init mmcecon_tty_init(void)
{
	memset(&mmcecon_driver, 0, sizeof(mmcecon_driver));
	mmcecon_driver.magic = TTY_DRIVER_MAGIC;
	mmcecon_driver.driver_name = "mmcecon";
	mmcecon_driver.name = "ttyMC";
	mmcecon_driver.major = MMCECON_MAJOR;
	mmcecon_driver.minor_start = 0;
	mmcecon_driver.num = 1;
	mmcecon_driver.type = TTY_DRIVER_TYPE_SERIAL;
	mmcecon_driver.subtype = SERIAL_TYPE_NORMAL;
	mmcecon_driver.init_termios = tty_std_termios;
	mmcecon_driver.init_termios.c_cflag =
		B115200 | CS8 | CREAD | HUPCL | CLOCAL;
	mmcecon_driver.flags = TTY_DRIVER_REAL_RAW | TTY_DRIVER_NO_DEVFS;
	mmcecon_driver.refcount = &mmcecon_refcount;
	mmcecon_driver.table = mmcecon_table;
	mmcecon_driver.termios = mmcecon_termios;
	mmcecon_driver.termios_locked = mmcecon_termios_locked;
	mmcecon_driver.open = mmcecon_open;
	mmcecon_driver.close = mmcecon_close;
	mmcecon_driver.write = mmcecon_write;
	mmcecon_driver.put_char = mmcecon_put_char;
	mmcecon_driver.flush_chars = mmcecon_flush_chars;
	mmcecon_driver.write_room = mmcecon_write_room;
	mmcecon_driver.chars_in_buffer = mmcecon_chars_in_buffer;
	if (tty_register_driver(&mmcecon_driver))
		printk(KERN_ERR "mmcecon: cannot register ttyMC (major %d)\n",
		       MMCECON_MAJOR);
}

/* --- I/O thread ------------------------------------------------------ */

static void mmcecon_input(const char *rx, int n)
{
	struct tty_struct *tty;
	int i;

	down(&tty_sem);
	tty = mmcecon_tty;
	if (tty) {
		for (i = 0; i < n; i++) {
			if (tty->flip.count >= TTY_FLIPBUF_SIZE)
				break;
			tty_insert_flip_char(tty, rx[i], TTY_NORMAL);
		}
		tty_flip_buffer_push(tty);
	}
	up(&tty_sem);
}

static void mmcecon_output_done(void)
{
	struct tty_struct *tty;

	down(&tty_sem);
	tty = mmcecon_tty;
	if (tty) {
		if ((tty->flags & (1 << TTY_DO_WRITE_WAKEUP)) &&
		    tty->ldisc.write_wakeup)
			(tty->ldisc.write_wakeup)(tty);
		wake_up_interruptible(&tty->write_wait);
	}
	up(&tty_sem);
}

static int mmcecon_thread(void *unused)
{
	static char tx[CON_CHUNK], rx[CON_RX];
	unsigned long reported = 0;
	int host_open = 0, errors = 0;
	int n, want, rv, got;
	long timeout;

	daemonize();
	exit_files(current);
	strcpy(current->comm, "kmmcecon");
	spin_lock_irq(&current->sigmask_lock);
	sigfillset(&current->blocked);
	flush_signals(current);
	spin_unlock_irq(&current->sigmask_lock);
	current->flags |= PF_NOIO;

	for (;;) {
		down(&tx_sem);
		n = con_peek(tx, CON_CHUNK);
		want = mmcecon_tty ? CON_RX : 0;
		got = 0;
		if (n || want) {
			fx_lock();
			rv = fx_devctl(mmcecon_dev, MMCE_DEVCTL_DBG_IO, tx, n,
				       rx, want);
			fx_unlock();
			if (rv == -EOPNOTSUPP || rv == -ENODEV) {
				/* card swapped for one without the command */
				up(&tx_sem);
				printk(KERN_WARNING "mmcecon: %s stopped "
				       "answering DBG_IO (%d)\n", mmcecon_dev, rv);
				break;
			}
			if (rv < 0) {
				/* busy or pulled out: retry, then drop */
				if (++errors >= 3) {
					con_take(n);
					errors = 0;
				}
				up(&tx_sem);
				set_current_state(TASK_UNINTERRUPTIBLE);
				schedule_timeout(HZ);
				continue;
			}
			errors = 0;
			con_take(n);
			up(&tx_sem);
			if (n)
				mmcecon_output_done();
			got = rv & 0xffff;
			if (got > want)
				got = want;
			host_open = (rv >> 16) & MMCE_DBG_FLAG_HOST_OPEN;
			if (got)
				mmcecon_input(rx, got);
		} else
			up(&tx_sem);
		if (con_dropped != reported) {
			reported = con_dropped;
			/* goes through the ring once there is room again */
			printk(KERN_WARNING "mmcecon: %lu bytes of console "
			       "output dropped\n", reported);
		}

		/*
		 * printk never wakes us, so the ring is looked at every
		 * CON_POLL_OUT; tty writes and opens do wake us.
		 */
		if (n == CON_CHUNK || (want && got == want))
			timeout = 0;		/* more waiting */
		else if (con_used() || !mmcecon_tty)
			timeout = CON_POLL_OUT;
		else
			timeout = host_open ? CON_POLL_OPEN : CON_POLL_IDLE;
		if (timeout)
			interruptible_sleep_on_timeout(&con_wait, timeout);
	}

	unregister_console(&mmcecon_console);
	return 0;
}

/*
 * Push the ring out now, from process context.  For boot code that may
 * hang the machine before kmmcecon gets to run (IDE probing on third-party
 * adapters): call it right after the printk worth seeing.  No-op without
 * the console, in interrupts or with interrupts off (the RPC needs them).
 */
void mmcecon_sync(void)
{
	static char tx[CON_CHUNK];
	unsigned long flags;
	int n, rv, tries = 0;

	if (!mmcecon_dev[0] || in_interrupt())
		return;
	__save_flags(flags);
	if (!(flags & 1))		/* ST0_IE */
		return;
	down(&tx_sem);
	while ((n = con_peek(tx, CON_CHUNK)) > 0 && tries < 8) {
		fx_lock();
		rv = fx_devctl(mmcecon_dev, MMCE_DEVCTL_DBG_IO, tx, n, NULL, 0);
		fx_unlock();
		if (rv < 0) {
			tries++;
			continue;
		}
		con_take(n);
	}
	up(&tx_sem);
}

/* --- start ----------------------------------------------------------- */

static int __init mmcecon_caps(const char *dev)
{
	int rv;

	fx_lock();
	rv = fx_devctl(dev, MMCE_DEVCTL_CAPS, NULL, 0, NULL, 0);
	fx_unlock();
	return rv;
}

/*
 * Called by mmcehd_init() once fileXio serves.  @root_on_mmce: the root
 * is the MMCE image (console on unless "nommcecon"); @load_mmceman starts
 * mmceman.irx when there is no "mmceN:" device yet.
 */
int __init mmcecon_wanted(int root_on_mmce)
{
	return mmcecon_mode > 0 || (mmcecon_mode == 0 && root_on_mmce);
}

int __init mmcecon_init(int root_on_mmce, int (*load_mmceman)(void))
{
	char dev[8];
	int slot, rv = -ENODEV, loaded = 0;

	if (!mmcecon_wanted(root_on_mmce))
		return 0;
	for (slot = 0; slot < 2; slot++) {
		if (mmcecon_slot >= 0 && slot != mmcecon_slot)
			continue;
		sprintf(dev, "mmce%d:", slot);
		rv = mmcecon_caps(dev);
		if (rv == -ENODEV && !loaded) {
			load_mmceman();
			loaded = 1;
			rv = mmcecon_caps(dev);
		}
		if (rv >= 0 && (rv & MMCE_CAP_DBG_IO))
			break;
		printk(KERN_INFO "mmcecon: no USB console on %s (%d)\n",
		       dev, rv);
	}
	if (slot == 2)
		return -ENODEV;

	strcpy(mmcecon_dev, dev);
	mmcecon_tty_init();
	rv = kernel_thread(mmcecon_thread, NULL,
			   CLONE_FS | CLONE_FILES | CLONE_SIGHAND);
	if (rv < 0) {
		printk(KERN_ERR "mmcecon: no I/O thread (%d)\n", rv);
		return rv;
	}
	/* an extra console unless "console=ttyMC0" picked it */
	mmcecon_console.flags |= CON_ENABLED;
	register_console(&mmcecon_console);
	printk(KERN_INFO "mmcecon: console on the USB port of %s "
	       "(ttyMC0, major %d)\n", dev, MMCECON_MAJOR);
	return 0;
}
