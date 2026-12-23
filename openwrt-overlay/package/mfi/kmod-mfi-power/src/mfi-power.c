// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * mfi-power.c - Open-source GPL driver for Ubiquiti mFi power devices
 *
 * Supports:
 *  - Prolific PL7223 SPI energy-metering & relay controller on:
 *      mPower Mini (P1U/P1E), mPower (P3U/P3E), mPower Pro (P6E/P8U),
 *      In-Wall Outlet (IWO2U, latching relays)
 *  - Microchip PIC18F25K22 I2C dimmer & metering MCU on:
 *      In-Wall Dimmer (IWD1U / mFi-LD)
 *
 * Exposes /proc/power/ entries for full userspace compatibility with
 * mFi tools and standard REST/ubus daemons.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/of.h>
#include <linux/spi/spi.h>
#include <linux/i2c.h>
#include <linux/gpio/consumer.h>
#include <linux/math64.h>

#define MFI_MAX_OUTLETS		8
#define MFI_POLL_INTERVAL_MS	1000

/* PL7223 SPI command opcodes */
#define PL7223_CMD_STATUS	0xf000
#define PL7223_CMD_READ_SAMPLES	0x7000
#define PL7223_CMD_READ_CFG	0x780f
#define PL7223_CMD_WRITE_CFG	0xb80f
#define PL7223_CMD_READ_CFGVER	0x7818
#define PL7223_CMD_READ_DSPVER	0x63fc

#define PL7223_SAMPLE_LEN	144
#define PL7223_CFG_RELAY_BIT	BIT(5)
#define PL7223_CFG_AE_BIT	BIT(6)
#define PL7223_CFG_LATCH_PULSE	BIT(7)

/* PIC18F25K22 I2C register addresses (IWD1U) */
#define PIC_REG_CFG_RELAY	0x380f
#define PIC_REG_DIMMER_VAL	0x0012
#define PIC_REG_DIMMER_MODE	0x0013
#define PIC_REG_OUTPUT		0x0014
#define PIC_REG_DIMMER_VAL_ON	0x0022
#define PIC_REG_SAMPLES		0x7000

struct mfi_outlet {
	int index;			/* 1-based outlet number */
	int hw_channel;			/* 0-based mux channel or 0 */
	bool enabled;
	bool locked;
	bool relay_state;
	bool latching;
	bool is_dimmer;
	int dimmer_value;		/* 0..100 */
	bool dimmer_mode_dim;		/* true=dimmer, false=switch */

	/* Raw 48-bit PL7223 registers */
	u64 raw_v_rms;
	u64 raw_i_rms;
	u64 raw_active_pwr;
	u64 cf_count;

	/* Scaled nano-units (1e-9 V, A, W, PF, Wh) */
	s64 v_rms_n;
	s64 i_rms_n;
	s64 active_pwr_n;
	s64 pf_n;
	s64 energy_sum_n;

	u32 cfg_ver;
	u32 dsp_ver;

	/* Hardware owner */
	struct mfi_pl7223_dev *pl_dev;
	struct mfi_pic_dev *pic_dev;
};

struct mfi_pl7223_dev {
	struct spi_device *spi;
	struct gpio_descs *mux_gpios;	/* optional 3-pin 74HC138 A0,A1,A2 */
	struct gpio_desc *reset_gpio;	/* optional reset-enable GPIO */
	struct mutex lock;
	struct delayed_work poll_work;
	u32 num_outlets;
	u32 base_outlet;		/* 1-based starting outlet index */
	u32 outlet_map[MFI_MAX_OUTLETS];
	bool latching;
	u32 spi_errors;
};

struct mfi_pic_dev {
	struct i2c_client *client;
	struct gpio_desc *reset_gpio;
	struct mutex lock;
	struct delayed_work poll_work;
	u32 i2c_errors;
};

static DEFINE_MUTEX(g_mfi_lock);
static struct proc_dir_entry *g_proc_power;
static struct mfi_outlet g_outlets[MFI_MAX_OUTLETS];
static u32 g_total_outlets;
static u32 g_spi_err_total;

/*
 * Helper: format nano-unit integer (value * 10^-9) as decimal string "int.frac"
 */
static void format_nano(struct seq_file *m, s64 val_n)
{
	u64 abs_v;
	u64 whole, frac;

	if (val_n < 0) {
		seq_putc(m, '-');
		abs_v = (u64)(-val_n);
	} else {
		abs_v = (u64)val_n;
	}

	whole = div64_u64_rem(abs_v, 1000000000ULL, &frac);
	seq_printf(m, "%llu.%06llu\n", whole, div_u64(frac, 1000));
}

/*
 * Scale raw 48-bit PL7223 readings into nano-units using exact fixed-point math:
 *   V_rms (V)     = raw_v_rms / 2^22  -> nanoVolts = (raw * 1e9) >> 22
 *   I_rms (A)     = raw_i_rms / 2^24  -> nanoAmps  = (raw * 1e9) >> 24
 *   ActivePwr (W) = raw_pwr   / 2^24  -> nanoWatts = (raw * 1e9) >> 24
 *   Energy (Wh)   = cf_count * 0.3125 -> nanoWh    = cf_count * 312500000
 */
static void mfi_compute_scaled(struct mfi_outlet *out)
{
	u64 v_n, i_n, p_n, va_uva;
	u64 raw_p = out->raw_active_pwr;

	/* Sign-extend 48-bit active power if negative (bit 47 set -> clamp 0) */
	if (raw_p & BIT_ULL(47))
		raw_p = 0;

	/* Exact fixed-point scaling (zero 64-bit overflow for all 48-bit inputs):
	 *   V_rms: (raw * 10^9) / 2^22 = (raw * 15625000) / 2^16
	 *   I_rms: (raw * 10^9) / 2^24 = (raw * 15625000) / 2^18
	 *   P_act: (raw * 10^9) / 2^24 = (raw * 15625000) / 2^18
	 */
	v_n = ((out->raw_v_rms >> 16) * 15625000ULL) +
	      (((out->raw_v_rms & 0xffffULL) * 15625000ULL) >> 16);

	i_n = ((out->raw_i_rms >> 18) * 15625000ULL) +
	      (((out->raw_i_rms & 0x3ffffULL) * 15625000ULL) >> 18);

	p_n = ((raw_p >> 18) * 15625000ULL) +
	      (((raw_p & 0x3ffffULL) * 15625000ULL) >> 18);

	/* Apply Ubiquiti noise-floor and sanity limits */
	if (v_n < 10000000000ULL || v_n > 260000000000ULL)
		v_n = 0;
	if (i_n < 20000000ULL || i_n > 50000000000ULL)
		i_n = 0;
	if (p_n < 1000000000ULL || p_n > 6000000000000ULL)
		p_n = 0;

	out->v_rms_n = (s64)v_n;
	out->i_rms_n = (s64)i_n;
	out->active_pwr_n = (s64)p_n;

	/* Power Factor: P / (V * I), scaled to 1e9
	 * va_uva = (V_mV * I_uA) / 1000 = apparent power in micro-VA (10^-6 VA)
	 * pf_n   = (P_nW * 10^6) / va_uva = (P / VA) * 10^9
	 */
	if (p_n >= 1500000000ULL && v_n > 0 && i_n > 0) {
		va_uva = div64_u64(div64_u64(v_n, 1000000ULL) *
				   div64_u64(i_n, 1000ULL), 1000ULL);
		if (va_uva > 0) {
			u64 pf = div64_u64(p_n * 1000000ULL, va_uva);
			if (pf > 1000000000ULL)
				pf = 1000000000ULL;
			out->pf_n = (s64)pf;
		} else {
			out->pf_n = 0;
		}
	} else {
		out->pf_n = 0;
	}

	/* Energy: 3200 imp/kWh -> 0.3125 Wh/pulse = 312,500,000 nWh/pulse */
	out->energy_sum_n = (s64)(out->cf_count * 312500000ULL);
}

/* ---------------- Prolific PL7223 SPI transport ---------------- */

static void pl7223_select_mux(struct mfi_pl7223_dev *dev, int hw_channel)
{
	if (!dev->mux_gpios || dev->mux_gpios->ndescs < 3)
		return;

	gpiod_set_value(dev->mux_gpios->desc[0], (hw_channel >> 0) & 1);
	gpiod_set_value(dev->mux_gpios->desc[1], (hw_channel >> 1) & 1);
	gpiod_set_value(dev->mux_gpios->desc[2], (hw_channel >> 2) & 1);
	udelay(4);
}

static int pl7223_xfer_raw(struct mfi_pl7223_dev *dev, int hw_channel,
			   u16 cmd, const u8 *tx_data, u8 *rx_data, size_t len)
{
	u8 cmd_tx[2] = { (u8)(cmd >> 8), (u8)(cmd & 0xff) };
	u8 cmd_rx[2] = { 0, 0 };
	struct spi_transfer xfers[2];
	struct spi_message msg;
	int ret;

	memset(xfers, 0, sizeof(xfers));
	spi_message_init(&msg);

	xfers[0].tx_buf = cmd_tx;
	xfers[0].rx_buf = cmd_rx;
	xfers[0].len = 2;
	xfers[0].speed_hz = 100000;
	spi_message_add_tail(&xfers[0], &msg);

	if (len > 0) {
		xfers[1].tx_buf = tx_data;
		xfers[1].rx_buf = rx_data;
		xfers[1].len = len;
		xfers[1].speed_hz = 100000;
		spi_message_add_tail(&xfers[1], &msg);
	}

	spi_bus_lock(dev->spi->controller);
	pl7223_select_mux(dev, hw_channel);
	ret = spi_sync_locked(dev->spi, &msg);
	udelay(3);
	spi_bus_unlock(dev->spi->controller);

	if (ret == 0 && !(cmd_rx[1] & 0x01)) {
		dev->spi_errors++;
		g_spi_err_total++;
		return -EIO;
	}

	return ret;
}

static int pl7223_read_cfg_bytes(struct mfi_pl7223_dev *dev, int hw_channel,
				 u16 base_cmd, u8 *buf, size_t len)
{
	size_t i;
	int ret;
	u8 zero = 0;

	for (i = 0; i < len; i++) {
		ret = pl7223_xfer_raw(dev, hw_channel, base_cmd + i,
				      &zero, &buf[i], 1);
		if (ret)
			return ret;
		udelay(1);
	}
	return 0;
}

static int pl7223_write_cfg_byte(struct mfi_pl7223_dev *dev, int hw_channel,
				 u16 cmd, u8 val)
{
	u8 rx = 0;
	return pl7223_xfer_raw(dev, hw_channel, cmd, &val, &rx, 1);
}

static int pl7223_read_relay(struct mfi_outlet *out)
{
	u8 val = 0;
	int ret;

	mutex_lock(&out->pl_dev->lock);
	ret = pl7223_read_cfg_bytes(out->pl_dev, out->hw_channel,
				    PL7223_CMD_READ_CFG, &val, 1);
	mutex_unlock(&out->pl_dev->lock);

	if (ret)
		return ret;

	out->relay_state = !!(val & PL7223_CFG_RELAY_BIT);
	return out->relay_state ? 1 : 0;
}

static int pl7223_write_relay(struct mfi_outlet *out, bool on, bool clear_ae)
{
	u8 val = 0;
	int ret;

	/* Locked means frozen in BOTH directions: over-current protection relies on it */
	if (out->locked && on != out->relay_state)
		return -EPERM;

	if (on)
		val |= PL7223_CFG_RELAY_BIT;
	if (clear_ae)
		val |= PL7223_CFG_AE_BIT;

	mutex_lock(&out->pl_dev->lock);
	ret = pl7223_write_cfg_byte(out->pl_dev, out->hw_channel,
				    PL7223_CMD_WRITE_CFG, val);
	if (!ret && out->latching) {
		usleep_range(10000, 12000);
		ret = pl7223_write_cfg_byte(out->pl_dev, out->hw_channel,
					    PL7223_CMD_WRITE_CFG,
					    val | PL7223_CFG_LATCH_PULSE);
		if (!ret) {
			usleep_range(10000, 12000);
			ret = pl7223_write_cfg_byte(out->pl_dev, out->hw_channel,
						    PL7223_CMD_WRITE_CFG,
						    val & (PL7223_CFG_RELAY_BIT |
							   PL7223_CFG_AE_BIT));
			usleep_range(10000, 12000);
		}
	}
	mutex_unlock(&out->pl_dev->lock);

	if (!ret)
		out->relay_state = on;
	return ret;
}

static int pl7223_clear_ae(struct mfi_outlet *out)
{
	u8 cur = 0, base;
	int ret;

	mutex_lock(&out->pl_dev->lock);
	ret = pl7223_read_cfg_bytes(out->pl_dev, out->hw_channel,
				    PL7223_CMD_READ_CFG, &cur, 1);
	if (ret) {
		mutex_unlock(&out->pl_dev->lock);
		return ret;
	}
	base = cur & PL7223_CFG_RELAY_BIT;
	out->relay_state = !!base;
	ret = pl7223_write_cfg_byte(out->pl_dev, out->hw_channel,
				    PL7223_CMD_WRITE_CFG,
				    base | PL7223_CFG_AE_BIT);
	if (!ret) {
		usleep_range(1000, 1500);
		ret = pl7223_write_cfg_byte(out->pl_dev, out->hw_channel,
					    PL7223_CMD_WRITE_CFG, base);
	}
	mutex_unlock(&out->pl_dev->lock);
	if (!ret) {
		out->cf_count = 0;
		out->energy_sum_n = 0;
	}
	return ret;
}

static int pl7223_reset_outlet(struct mfi_outlet *out)
{
	struct mfi_pl7223_dev *dev = out->pl_dev;

	if (!dev->reset_gpio)
		return -ENODEV;

	mutex_lock(&dev->lock);
	spi_bus_lock(dev->spi->controller);
	pl7223_select_mux(dev, out->hw_channel);
	udelay(100);
	gpiod_set_value(dev->reset_gpio, 1);	/* active-low -> physical LOW */
	udelay(100);
	gpiod_set_value(dev->reset_gpio, 0);	/* active-low -> physical HIGH */
	spi_bus_unlock(dev->spi->controller);
	msleep(200);
	mutex_unlock(&dev->lock);
	return 0;
}

static u64 le48_to_u64(const u8 *p)
{
	return ((u64)p[0]) |
	       ((u64)p[1] << 8) |
	       ((u64)p[2] << 16) |
	       ((u64)p[3] << 24) |
	       ((u64)p[4] << 32) |
	       ((u64)p[5] << 40);
}

static void pl7223_poll_outlet(struct mfi_outlet *out)
{
	u8 status = 0;
	u8 zero = 0;
	u8 *buf;
	int ret;

	buf = kzalloc(PL7223_SAMPLE_LEN, GFP_KERNEL);
	if (!buf)
		return;

	mutex_lock(&out->pl_dev->lock);
	ret = pl7223_xfer_raw(out->pl_dev, out->hw_channel,
			      PL7223_CMD_STATUS, &zero, &status, 1);
	if (!ret && (status & 0x80)) {
		usleep_range(1000, 1500);
		ret = pl7223_xfer_raw(out->pl_dev, out->hw_channel,
				      PL7223_CMD_READ_SAMPLES, NULL,
				      buf, PL7223_SAMPLE_LEN);
		if (!ret) {
			out->raw_v_rms = le48_to_u64(&buf[0]);
			out->raw_i_rms = le48_to_u64(&buf[6]);
			out->raw_active_pwr = le48_to_u64(&buf[120]);
			out->cf_count = le48_to_u64(&buf[138]);
			mfi_compute_scaled(out);
		}
	}
	mutex_unlock(&out->pl_dev->lock);

	kfree(buf);
}

static void pl7223_poll_work(struct work_struct *work)
{
	struct mfi_pl7223_dev *dev =
		container_of(work, struct mfi_pl7223_dev, poll_work.work);
	u32 i;

	for (i = 0; i < dev->num_outlets; i++) {
		u32 idx = (dev->base_outlet - 1) + i;
		if (idx < MFI_MAX_OUTLETS && g_outlets[idx].pl_dev == dev)
			pl7223_poll_outlet(&g_outlets[idx]);
	}

	schedule_delayed_work(&dev->poll_work,
			      msecs_to_jiffies(MFI_POLL_INTERVAL_MS));
}

/* ---------------- Microchip PIC18F25K22 I2C transport (IWD1U) ---------------- */

static int pic_i2c_write(struct mfi_pic_dev *dev, u16 reg, const u8 *data, size_t len)
{
	u8 buf[16];
	int ret;

	if (len + 2 > sizeof(buf))
		return -EINVAL;

	buf[0] = (u8)(reg >> 8);
	buf[1] = (u8)(reg & 0xff);
	if (len)
		memcpy(&buf[2], data, len);

	mutex_lock(&dev->lock);
	ret = i2c_master_send(dev->client, buf, len + 2);
	mutex_unlock(&dev->lock);

	if (ret < 0) {
		dev->i2c_errors++;
		return ret;
	}
	return 0;
}

static int pic_i2c_read(struct mfi_pic_dev *dev, u16 reg, u8 *data, size_t len)
{
	u8 addr_buf[2] = { (u8)(reg >> 8), (u8)(reg & 0xff) };
	struct i2c_msg msgs[2] = {
		{
			.addr = dev->client->addr,
			.flags = 0,
			.len = 2,
			.buf = addr_buf,
		},
		{
			.addr = dev->client->addr,
			.flags = I2C_M_RD,
			.len = len,
			.buf = data,
		},
	};
	int ret;

	mutex_lock(&dev->lock);
	ret = i2c_transfer(dev->client->adapter, msgs, 2);
	mutex_unlock(&dev->lock);

	if (ret != 2) {
		dev->i2c_errors++;
		return ret < 0 ? ret : -EIO;
	}
	return 0;
}

static int pic_write_relay(struct mfi_outlet *out, bool on)
{
	u8 val = on ? PL7223_CFG_RELAY_BIT : 0x00;
	int ret;

	/* Locked means frozen in BOTH directions: over-current protection relies on it */
	if (out->locked && on != out->relay_state)
		return -EPERM;

	ret = pic_i2c_write(out->pic_dev, PIC_REG_CFG_RELAY, &val, 1);
	if (!ret)
		out->relay_state = on;
	return ret;
}

static int pic_write_dimmer(struct mfi_outlet *out, int level)
{
	u8 payload[3];
	int ret;

	if (level < 0)
		level = 0;
	if (level > 100)
		level = 100;

	/* PIC18F25K22 reg 0x0012 expects [level_hi, level_lo, ramp_sec] */
	payload[0] = (u8)((level >> 8) & 0xff);
	payload[1] = (u8)(level & 0xff);
	payload[2] = 0;
	ret = pic_i2c_write(out->pic_dev, PIC_REG_DIMMER_VAL, payload, 3);
	if (!ret)
		out->dimmer_value = level;
	return ret;
}

static void pic_poll_work(struct work_struct *work)
{
	struct mfi_pic_dev *dev =
		container_of(work, struct mfi_pic_dev, poll_work.work);
	struct mfi_outlet *out = &g_outlets[0];
	u8 reg_val = 0;
	u8 dim_buf[2] = { 0, 0 };

	if (out->pic_dev == dev) {
		if (!pic_i2c_read(dev, PIC_REG_CFG_RELAY, &reg_val, 1))
			out->relay_state = !!(reg_val & PL7223_CFG_RELAY_BIT);
		if (!pic_i2c_read(dev, PIC_REG_DIMMER_VAL, dim_buf, 2))
			out->dimmer_value = ((int)dim_buf[0] << 8) | dim_buf[1];
	}

	schedule_delayed_work(&dev->poll_work,
			      msecs_to_jiffies(MFI_POLL_INTERVAL_MS));
}

/* ---------------- Unified /proc/power/ interface ---------------- */

static int parse_int_from_user(const char __user *ubuf, size_t count, long *out_val)
{
	char kbuf[32];
	size_t len = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	return kstrtol(strim(kbuf), 0, out_val);
}

static int parse_s64_from_user(const char __user *ubuf, size_t count, s64 *out_val)
{
	char kbuf[32];
	size_t len = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	return kstrtos64(strim(kbuf), 0, out_val);
}

/* relayN / outputN */
static int proc_relay_show(struct seq_file *m, void *v)
{
	struct mfi_outlet *out = m->private;

	if (out->pl_dev)
		pl7223_read_relay(out);
	seq_printf(m, "%d\n", out->relay_state ? 1 : 0);
	return 0;
}

static int proc_relay_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_relay_show, pde_data(inode));
}

static ssize_t proc_relay_write(struct file *file, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	struct mfi_outlet *out = pde_data(file_inode(file));
	long val;
	int ret;

	ret = parse_int_from_user(ubuf, count, &val);
	if (ret)
		return ret;

	if (out->pl_dev)
		ret = pl7223_write_relay(out, val != 0, false);
	else if (out->pic_dev)
		ret = pic_write_relay(out, val != 0);
	else
		ret = -ENODEV;

	return ret ? ret : count;
}

static const struct proc_ops proc_relay_ops = {
	.proc_open    = proc_relay_open,
	.proc_read    = seq_read,
	.proc_write   = proc_relay_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* enabledN */
static int proc_enabled_show(struct seq_file *m, void *v)
{
	struct mfi_outlet *out = m->private;
	seq_printf(m, "%d\n", out->enabled ? 1 : 0);
	return 0;
}

static int proc_enabled_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_enabled_show, pde_data(inode));
}

static ssize_t proc_enabled_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct mfi_outlet *out = pde_data(file_inode(file));
	long val;
	int ret;

	ret = parse_int_from_user(ubuf, count, &val);
	if (ret)
		return ret;

	out->enabled = (val != 0);
	return count;
}

static const struct proc_ops proc_enabled_ops = {
	.proc_open    = proc_enabled_open,
	.proc_read    = seq_read,
	.proc_write   = proc_enabled_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* lockN */
static int proc_lock_show(struct seq_file *m, void *v)
{
	struct mfi_outlet *out = m->private;
	seq_printf(m, "%d\n", out->locked ? 1 : 0);
	return 0;
}

static int proc_lock_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_lock_show, pde_data(inode));
}

static ssize_t proc_lock_write(struct file *file, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct mfi_outlet *out = pde_data(file_inode(file));
	long val;
	int ret;

	ret = parse_int_from_user(ubuf, count, &val);
	if (ret)
		return ret;

	out->locked = (val != 0);
	return count;
}

static const struct proc_ops proc_lock_ops = {
	.proc_open    = proc_lock_open,
	.proc_read    = seq_read,
	.proc_write   = proc_lock_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* clear_aeN & resetN */
static ssize_t proc_clear_ae_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct mfi_outlet *out = pde_data(file_inode(file));
	long val;
	int ret = parse_int_from_user(ubuf, count, &val);
	if (ret)
		return ret;
	if (val && out->pl_dev)
		ret = pl7223_clear_ae(out);
	return ret ? ret : count;
}

static const struct proc_ops proc_clear_ae_ops = {
	.proc_write = proc_clear_ae_write,
};

static ssize_t proc_reset_write(struct file *file, const char __user *ubuf,
				size_t count, loff_t *ppos)
{
	struct mfi_outlet *out = pde_data(file_inode(file));
	long val;
	int ret = parse_int_from_user(ubuf, count, &val);
	if (ret)
		return ret;
	if (val && out->pl_dev)
		ret = pl7223_reset_outlet(out);
	return ret ? ret : count;
}

static const struct proc_ops proc_reset_ops = {
	.proc_write = proc_reset_write,
};

/* Macro to define nano-unit read/write proc entries */
#define DEFINE_NANO_PROC(fname, field)					\
static int proc_##fname##_show(struct seq_file *m, void *v)		\
{									\
	struct mfi_outlet *out = m->private;				\
	format_nano(m, out->field);					\
	return 0;							\
}									\
static int proc_##fname##_open(struct inode *inode, struct file *file)	\
{									\
	return single_open(file, proc_##fname##_show, pde_data(inode));	\
}									\
static ssize_t proc_##fname##_write(struct file *file,			\
				    const char __user *ubuf,		\
				    size_t count, loff_t *ppos)		\
{									\
	struct mfi_outlet *out = pde_data(file_inode(file));		\
	s64 val;							\
	int ret = parse_s64_from_user(ubuf, count, &val);		\
	if (ret)							\
		return ret;						\
	out->field = val;						\
	return count;							\
}									\
static const struct proc_ops proc_##fname##_ops = {			\
	.proc_open    = proc_##fname##_open,				\
	.proc_read    = seq_read,					\
	.proc_write   = proc_##fname##_write,				\
	.proc_lseek   = seq_lseek,					\
	.proc_release = single_release,					\
}

DEFINE_NANO_PROC(v_rms, v_rms_n);
DEFINE_NANO_PROC(i_rms, i_rms_n);
DEFINE_NANO_PROC(active_pwr, active_pwr_n);
DEFINE_NANO_PROC(pf, pf_n);
DEFINE_NANO_PROC(energy_sum, energy_sum_n);

/* Macro to define raw u64 read-only proc entries */
#define DEFINE_RAW_PROC(fname, field)					\
static int proc_##fname##_show(struct seq_file *m, void *v)		\
{									\
	struct mfi_outlet *out = m->private;				\
	seq_printf(m, "%llu\n", out->field);				\
	return 0;							\
}									\
static int proc_##fname##_open(struct inode *inode, struct file *file)	\
{									\
	return single_open(file, proc_##fname##_show, pde_data(inode));	\
}									\
static const struct proc_ops proc_##fname##_ops = {			\
	.proc_open    = proc_##fname##_open,				\
	.proc_read    = seq_read,					\
	.proc_lseek   = seq_lseek,					\
	.proc_release = single_release,					\
}

DEFINE_RAW_PROC(raw_v_rms, raw_v_rms);
DEFINE_RAW_PROC(raw_i_rms, raw_i_rms);
DEFINE_RAW_PROC(raw_active_pwr, raw_active_pwr);
DEFINE_RAW_PROC(cf_count, cf_count);

/* dimmer_valueN & dimmer_modeN (IWD1U) */
static int proc_dimmer_val_show(struct seq_file *m, void *v)
{
	struct mfi_outlet *out = m->private;
	seq_printf(m, "%d\n", out->dimmer_value);
	return 0;
}

static int proc_dimmer_val_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_dimmer_val_show, pde_data(inode));
}

static ssize_t proc_dimmer_val_write(struct file *file, const char __user *ubuf,
				     size_t count, loff_t *ppos)
{
	struct mfi_outlet *out = pde_data(file_inode(file));
	long val;
	int ret;

	ret = parse_int_from_user(ubuf, count, &val);
	if (ret)
		return ret;

	if (out->pic_dev)
		ret = pic_write_dimmer(out, (int)val);
	else
		ret = -ENODEV;

	return ret ? ret : count;
}

static const struct proc_ops proc_dimmer_val_ops = {
	.proc_open    = proc_dimmer_val_open,
	.proc_read    = seq_read,
	.proc_write   = proc_dimmer_val_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int proc_dimmer_mode_show(struct seq_file *m, void *v)
{
	struct mfi_outlet *out = m->private;
	seq_printf(m, "%s\n", out->dimmer_mode_dim ? "dimmer" : "switch");
	return 0;
}

static int proc_dimmer_mode_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_dimmer_mode_show, pde_data(inode));
}

static ssize_t proc_dimmer_mode_write(struct file *file, const char __user *ubuf,
				      size_t count, loff_t *ppos)
{
	struct mfi_outlet *out = pde_data(file_inode(file));
	char kbuf[16];
	size_t len = min(count, sizeof(kbuf) - 1);
	u8 mode_byte;

	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	if (!strcmp(strim(kbuf), "dimmer") || !strcmp(strim(kbuf), "1")) {
		out->dimmer_mode_dim = true;
		mode_byte = 1;
	} else {
		out->dimmer_mode_dim = false;
		mode_byte = 0;
	}

	if (out->pic_dev)
		pic_i2c_write(out->pic_dev, PIC_REG_DIMMER_MODE, &mode_byte, 1);

	return count;
}

static const struct proc_ops proc_dimmer_mode_ops = {
	.proc_open    = proc_dimmer_mode_open,
	.proc_read    = seq_read,
	.proc_write   = proc_dimmer_mode_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* Global diagnostics */
static int proc_spi_err_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%u\n", g_spi_err_total);
	return 0;
}

static int proc_spi_err_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_spi_err_show, NULL);
}

static const struct proc_ops proc_spi_err_ops = {
	.proc_open    = proc_spi_err_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int proc_meter_ver_show(struct seq_file *m, void *v)
{
	u32 i;

	for (i = 0; i < g_total_outlets && i < MFI_MAX_OUTLETS; i++) {
		seq_printf(m, "outlet %d: cfg=0x%08x dsp=0x%08x\n",
			   g_outlets[i].index, g_outlets[i].cfg_ver,
			   g_outlets[i].dsp_ver);
	}
	return 0;
}

static int proc_meter_ver_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_meter_ver_show, NULL);
}

static const struct proc_ops proc_meter_ver_ops = {
	.proc_open    = proc_meter_ver_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static void mfi_register_outlet_proc(struct mfi_outlet *out)
{
	char name[32];

	if (!g_proc_power)
		return;

	snprintf(name, sizeof(name), "relay%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_relay_ops, out);
	snprintf(name, sizeof(name), "output%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_relay_ops, out);
	snprintf(name, sizeof(name), "enabled%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_enabled_ops, out);
	snprintf(name, sizeof(name), "lock%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_lock_ops, out);
	snprintf(name, sizeof(name), "v_rms%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_v_rms_ops, out);
	snprintf(name, sizeof(name), "i_rms%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_i_rms_ops, out);
	snprintf(name, sizeof(name), "active_pwr%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_active_pwr_ops, out);
	snprintf(name, sizeof(name), "pf%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_pf_ops, out);
	snprintf(name, sizeof(name), "energy_sum%d", out->index);
	proc_create_data(name, 0644, g_proc_power, &proc_energy_sum_ops, out);
	snprintf(name, sizeof(name), "raw_v_rms%d", out->index);
	proc_create_data(name, 0444, g_proc_power, &proc_raw_v_rms_ops, out);
	snprintf(name, sizeof(name), "raw_i_rms%d", out->index);
	proc_create_data(name, 0444, g_proc_power, &proc_raw_i_rms_ops, out);
	snprintf(name, sizeof(name), "raw_active_pwr%d", out->index);
	proc_create_data(name, 0444, g_proc_power, &proc_raw_active_pwr_ops, out);
	snprintf(name, sizeof(name), "cf_count%d", out->index);
	proc_create_data(name, 0444, g_proc_power, &proc_cf_count_ops, out);
	snprintf(name, sizeof(name), "clear_ae%d", out->index);
	proc_create_data(name, 0200, g_proc_power, &proc_clear_ae_ops, out);
	snprintf(name, sizeof(name), "reset%d", out->index);
	proc_create_data(name, 0200, g_proc_power, &proc_reset_ops, out);

	if (out->is_dimmer) {
		snprintf(name, sizeof(name), "dimmer_value%d", out->index);
		proc_create_data(name, 0644, g_proc_power, &proc_dimmer_val_ops, out);
		snprintf(name, sizeof(name), "dimmer_mode%d", out->index);
		proc_create_data(name, 0644, g_proc_power, &proc_dimmer_mode_ops, out);
	}
}

/* ---------------- SPI & I2C driver probe/remove ---------------- */

static int mfi_pl7223_probe(struct spi_device *spi)
{
	struct device *d = &spi->dev;
	struct mfi_pl7223_dev *dev;
	u32 num = 1, base = 1;
	u32 i;
	int ret;

	dev = devm_kzalloc(d, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->spi = spi;
	mutex_init(&dev->lock);

	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	if (!spi->max_speed_hz || spi->max_speed_hz > 100000)
		spi->max_speed_hz = 100000;
	ret = spi_setup(spi);
	if (ret)
		return ret;

	of_property_read_u32(d->of_node, "ubnt,num-outlets", &num);
	if (num < 1 || num > MFI_MAX_OUTLETS)
		num = 1;
	of_property_read_u32(d->of_node, "ubnt,outlet-index", &base);
	if (base < 1 || base + num - 1 > MFI_MAX_OUTLETS)
		base = 1;

	dev->num_outlets = num;
	dev->base_outlet = base;
	dev->latching = of_property_read_bool(d->of_node, "ubnt,latching-relay");

	if (of_property_read_u32_array(d->of_node, "ubnt,outlet-map",
				       dev->outlet_map, num)) {
		for (i = 0; i < num; i++)
			dev->outlet_map[i] = i + 1;
	}

	dev->mux_gpios = devm_gpiod_get_array_optional(d, "mux", GPIOD_OUT_LOW);
	if (IS_ERR(dev->mux_gpios))
		return PTR_ERR(dev->mux_gpios);

	dev->reset_gpio = devm_gpiod_get_optional(d, "reset-enable", GPIOD_OUT_LOW);
	if (IS_ERR(dev->reset_gpio))
		return PTR_ERR(dev->reset_gpio);

	spi_set_drvdata(spi, dev);

	mutex_lock(&g_mfi_lock);
	for (i = 0; i < num; i++) {
		u32 slot = (base - 1) + i;
		struct mfi_outlet *out = &g_outlets[slot];
		u8 ver_buf[4] = { 0 };

		out->index = slot + 1;
		out->hw_channel = dev->outlet_map[i] > 0 ? dev->outlet_map[i] - 1 : 0;
		out->enabled = true;
		out->latching = dev->latching;
		out->pl_dev = dev;

		if (!pl7223_read_cfg_bytes(dev, out->hw_channel,
					   PL7223_CMD_READ_CFGVER, ver_buf, 4))
			out->cfg_ver = ((u32)ver_buf[0] << 24) |
				       ((u32)ver_buf[1] << 16) |
				       ((u32)ver_buf[2] << 8) |
				       (u32)ver_buf[3];
		if (!pl7223_xfer_raw(dev, out->hw_channel,
				     PL7223_CMD_READ_DSPVER, NULL, ver_buf, 4))
			out->dsp_ver = ((u32)ver_buf[0] << 24) |
				       ((u32)ver_buf[1] << 16) |
				       ((u32)ver_buf[2] << 8) |
				       (u32)ver_buf[3];

		mfi_register_outlet_proc(out);
		if (slot + 1 > g_total_outlets)
			g_total_outlets = slot + 1;
	}
	mutex_unlock(&g_mfi_lock);

	INIT_DELAYED_WORK(&dev->poll_work, pl7223_poll_work);
	schedule_delayed_work(&dev->poll_work, msecs_to_jiffies(250));

	dev_info(d, "mfi-power: PL7223 initialized (%u outlet%s, base=%u%s)\n",
		 num, num > 1 ? "s" : "", base,
		 dev->latching ? ", latching" : "");
	return 0;
}

static void mfi_pl7223_remove(struct spi_device *spi)
{
	struct mfi_pl7223_dev *dev = spi_get_drvdata(spi);
	int i;

	cancel_delayed_work_sync(&dev->poll_work);
	mutex_lock(&g_mfi_lock);
	for (i = 0; i < MFI_MAX_OUTLETS; i++) {
		if (g_outlets[i].pl_dev == dev) {
			g_outlets[i].enabled = false;
			g_outlets[i].pl_dev = NULL;
		}
	}
	mutex_unlock(&g_mfi_lock);
}

static const struct of_device_id mfi_pl7223_of_match[] = {
	{ .compatible = "ubnt,mfi-pl7223" },
	{ }
};
MODULE_DEVICE_TABLE(of, mfi_pl7223_of_match);

static struct spi_driver mfi_pl7223_driver = {
	.driver = {
		.name = "mfi-pl7223",
		.of_match_table = mfi_pl7223_of_match,
	},
	.probe = mfi_pl7223_probe,
	.remove = mfi_pl7223_remove,
};

static int mfi_pic_probe(struct i2c_client *client)
{
	struct mfi_pic_dev *dev;
	struct mfi_outlet *out;

	dev = devm_kzalloc(&client->dev, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->client = client;
	mutex_init(&dev->lock);
	dev->reset_gpio = devm_gpiod_get_optional(&client->dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(dev->reset_gpio))
		return PTR_ERR(dev->reset_gpio);

	i2c_set_clientdata(client, dev);

	mutex_lock(&g_mfi_lock);
	out = &g_outlets[0];
	out->index = 1;
	out->enabled = true;
	out->is_dimmer = true;
	out->dimmer_mode_dim = true;
	out->pic_dev = dev;
	g_total_outlets = 1;
	mfi_register_outlet_proc(out);
	mutex_unlock(&g_mfi_lock);

	INIT_DELAYED_WORK(&dev->poll_work, pic_poll_work);
	schedule_delayed_work(&dev->poll_work, msecs_to_jiffies(250));

	dev_info(&client->dev, "mfi-power: PIC18F25K22 dimmer initialized @ 0x%02x\n",
		 client->addr);
	return 0;
}

static void mfi_pic_remove(struct i2c_client *client)
{
	struct mfi_pic_dev *dev = i2c_get_clientdata(client);
	int i;

	cancel_delayed_work_sync(&dev->poll_work);
	mutex_lock(&g_mfi_lock);
	for (i = 0; i < MFI_MAX_OUTLETS; i++) {
		if (g_outlets[i].pic_dev == dev) {
			g_outlets[i].enabled = false;
			g_outlets[i].pic_dev = NULL;
		}
	}
	mutex_unlock(&g_mfi_lock);
}

static const struct of_device_id mfi_pic_of_match[] = {
	{ .compatible = "ubnt,mfi-pic18f25k22" },
	{ }
};
MODULE_DEVICE_TABLE(of, mfi_pic_of_match);

static const struct i2c_device_id mfi_pic_id[] = {
	{ "mfi-pic18f25k22", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mfi_pic_id);

static struct i2c_driver mfi_pic_driver = {
	.driver = {
		.name = "mfi-pic18f25k22",
		.of_match_table = mfi_pic_of_match,
	},
	.probe = mfi_pic_probe,
	.remove = mfi_pic_remove,
	.id_table = mfi_pic_id,
};

static int __init mfi_power_init(void)
{
	int ret;

	g_proc_power = proc_mkdir("power", NULL);
	if (g_proc_power) {
		proc_create("spi_err_counter", 0444, g_proc_power, &proc_spi_err_ops);
		proc_create("meter_ic_ver", 0444, g_proc_power, &proc_meter_ver_ops);
	}

	ret = spi_register_driver(&mfi_pl7223_driver);
	if (ret)
		goto err_proc;

	ret = i2c_add_driver(&mfi_pic_driver);
	if (ret)
		goto err_spi;

	return 0;

err_spi:
	spi_unregister_driver(&mfi_pl7223_driver);
err_proc:
	remove_proc_subtree("power", NULL);
	return ret;
}

static void __exit mfi_power_exit(void)
{
	remove_proc_subtree("power", NULL);
	i2c_del_driver(&mfi_pic_driver);
	spi_unregister_driver(&mfi_pl7223_driver);
}

module_init(mfi_power_init);
module_exit(mfi_power_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("OpenWrt mFi Contributors");
MODULE_DESCRIPTION("GPL driver for Ubiquiti mFi PL7223 SPI meters and PIC18F25K22 dimmer");
