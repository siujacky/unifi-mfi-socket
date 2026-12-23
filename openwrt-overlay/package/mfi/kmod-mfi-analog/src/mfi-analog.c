// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * mfi-analog.c - Open-source GPL driver for Ubiquiti mFi mPort MCP3424 ADC
 *
 * Drives the Microchip MCP3424 4-channel 18-bit I2C Delta-Sigma ADC
 * (address 0x68 on bit-banged I2C SDA=GPIO22, SCL=GPIO23).
 * Exposes /proc/analog/{ai,gain,rate,mode,enabled}1..4.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/math64.h>

#define MCP3424_NUM_CH		4
#define MCP3424_POLL_MS		250

#define MCP3424_CFG_RDY		BIT(7)
#define MCP3424_CFG_CH_SHIFT	5
#define MCP3424_CFG_CONT	BIT(4)
#define MCP3424_CFG_RATE_SHIFT	2

struct mcp3424_ch {
	int ch;			/* 0..3 */
	bool enabled;
	bool continuous;
	u8 rate_bits;		/* 0=12b, 1=14b, 2=16b, 3=18b */
	u8 gain_bits;		/* 0=1x, 1=2x, 2=4x, 3=8x */
	s64 nano_volts;
	struct mfi_analog_dev *dev;
};

struct mfi_analog_dev {
	struct i2c_client *client;
	struct mutex lock;
	struct delayed_work poll_work;
	struct proc_dir_entry *proc_dir;
	struct mcp3424_ch ch[MCP3424_NUM_CH];
	int cur_ch;
};

static const u32 rate_bits_to_res[4] = { 12, 14, 16, 18 };
static const u32 gain_bits_to_val[4] = { 1, 2, 4, 8 };
/* LSB in nanoVolts for 12/14/16/18-bit at PGA gain 1x (Vref = 2.048V) */
static const u32 rate_lsb_nv[4] = { 1000000, 250000, 62500, 15625 };

static u8 mcp3424_make_cfg(const struct mcp3424_ch *c)
{
	return MCP3424_CFG_RDY |
	       ((c->ch & 0x3) << MCP3424_CFG_CH_SHIFT) |
	       (c->continuous ? MCP3424_CFG_CONT : 0) |
	       ((c->rate_bits & 0x3) << MCP3424_CFG_RATE_SHIFT) |
	       (c->gain_bits & 0x3);
}

static int mcp3424_sample_channel(struct mfi_analog_dev *dev,
				  struct mcp3424_ch *c)
{
	u8 cfg = mcp3424_make_cfg(c);
	u8 buf[4] = { 0 };
	int len = (c->rate_bits == 3) ? 4 : 3;
	int tries, ret;
	s32 raw;
	u32 lsb_nv;

	mutex_lock(&dev->lock);
	ret = i2c_master_send(dev->client, &cfg, 1);
	if (ret < 0)
		goto out;

	for (tries = 0; tries < 10; tries++) {
		msleep(c->rate_bits == 3 ? 40 : 10);
		ret = i2c_master_recv(dev->client, buf, len);
		if (ret != len) {
			ret = ret < 0 ? ret : -EIO;
			goto out;
		}
		if (!(buf[len - 1] & MCP3424_CFG_RDY))
			break;
	}

	if (buf[len - 1] & MCP3424_CFG_RDY) {
		ret = -ETIMEDOUT;
		goto out;
	}

	if (c->rate_bits == 3) {
		raw = ((s32)(s8)(buf[0] << 6) >> 6) << 16 |
		      ((s32)buf[1] << 8) | buf[2];
	} else {
		raw = (s16)(((u16)buf[0] << 8) | buf[1]);
	}

	lsb_nv = rate_lsb_nv[c->rate_bits] / gain_bits_to_val[c->gain_bits];
	c->nano_volts = (s64)raw * (s64)lsb_nv;
	ret = 0;
out:
	mutex_unlock(&dev->lock);
	return ret;
}

static void mcp3424_poll_work(struct work_struct *work)
{
	struct mfi_analog_dev *dev =
		container_of(work, struct mfi_analog_dev, poll_work.work);
	int i;

	for (i = 0; i < MCP3424_NUM_CH; i++) {
		int idx = (dev->cur_ch + i) % MCP3424_NUM_CH;
		if (dev->ch[idx].enabled) {
			mcp3424_sample_channel(dev, &dev->ch[idx]);
			dev->cur_ch = (idx + 1) % MCP3424_NUM_CH;
			break;
		}
	}

	schedule_delayed_work(&dev->poll_work, msecs_to_jiffies(MCP3424_POLL_MS));
}

static int parse_long_user(const char __user *ubuf, size_t count, long *val)
{
	char kbuf[32];
	size_t len = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';
	return kstrtol(strim(kbuf), 0, val);
}

static int proc_ai_show(struct seq_file *m, void *v)
{
	struct mcp3424_ch *c = m->private;
	s64 nv = c->nano_volts;
	u64 abs_v, whole, frac;

	if (nv < 0) {
		seq_putc(m, '-');
		abs_v = (u64)(-nv);
	} else {
		abs_v = (u64)nv;
	}
	whole = div64_u64_rem(abs_v, 1000000000ULL, &frac);
	seq_printf(m, "%llu.%06llu\n", whole, div_u64(frac, 1000));
	return 0;
}

static int proc_ai_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_ai_show, pde_data(inode));
}

static const struct proc_ops proc_ai_ops = {
	.proc_open    = proc_ai_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int proc_gain_show(struct seq_file *m, void *v)
{
	struct mcp3424_ch *c = m->private;
	seq_printf(m, "%u\n", gain_bits_to_val[c->gain_bits]);
	return 0;
}

static int proc_gain_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_gain_show, pde_data(inode));
}

static ssize_t proc_gain_write(struct file *file, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct mcp3424_ch *c = pde_data(file_inode(file));
	long val;
	int ret = parse_long_user(ubuf, count, &val);
	if (ret)
		return ret;
	switch (val) {
	case 1: c->gain_bits = 0; break;
	case 2: c->gain_bits = 1; break;
	case 4: c->gain_bits = 2; break;
	case 8: c->gain_bits = 3; break;
	default: return -EINVAL;
	}
	return count;
}

static const struct proc_ops proc_gain_ops = {
	.proc_open    = proc_gain_open,
	.proc_read    = seq_read,
	.proc_write   = proc_gain_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int proc_rate_show(struct seq_file *m, void *v)
{
	struct mcp3424_ch *c = m->private;
	seq_printf(m, "%u\n", rate_bits_to_res[c->rate_bits]);
	return 0;
}

static int proc_rate_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_rate_show, pde_data(inode));
}

static ssize_t proc_rate_write(struct file *file, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct mcp3424_ch *c = pde_data(file_inode(file));
	long val;
	int ret = parse_long_user(ubuf, count, &val);
	if (ret)
		return ret;
	switch (val) {
	case 12: case 240: c->rate_bits = 0; break;
	case 14: case 60:  c->rate_bits = 1; break;
	case 16: case 15:  c->rate_bits = 2; break;
	case 18: case 3:   c->rate_bits = 3; break;
	default: return -EINVAL;
	}
	return count;
}

static const struct proc_ops proc_rate_ops = {
	.proc_open    = proc_rate_open,
	.proc_read    = seq_read,
	.proc_write   = proc_rate_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int proc_mode_show(struct seq_file *m, void *v)
{
	struct mcp3424_ch *c = m->private;
	seq_printf(m, "%d\n", c->continuous ? 1 : 0);
	return 0;
}

static int proc_mode_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_mode_show, pde_data(inode));
}

static ssize_t proc_mode_write(struct file *file, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct mcp3424_ch *c = pde_data(file_inode(file));
	long val;
	int ret = parse_long_user(ubuf, count, &val);
	if (ret)
		return ret;
	c->continuous = (val != 0);
	return count;
}

static const struct proc_ops proc_mode_ops = {
	.proc_open    = proc_mode_open,
	.proc_read    = seq_read,
	.proc_write   = proc_mode_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int proc_enabled_show(struct seq_file *m, void *v)
{
	struct mcp3424_ch *c = m->private;
	seq_printf(m, "%d\n", c->enabled ? 1 : 0);
	return 0;
}

static int proc_enabled_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_enabled_show, pde_data(inode));
}

static ssize_t proc_enabled_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct mcp3424_ch *c = pde_data(file_inode(file));
	long val;
	int ret = parse_long_user(ubuf, count, &val);
	if (ret)
		return ret;
	c->enabled = (val != 0);
	return count;
}

static const struct proc_ops proc_enabled_ops = {
	.proc_open    = proc_enabled_open,
	.proc_read    = seq_read,
	.proc_write   = proc_enabled_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int mfi_analog_probe(struct i2c_client *client)
{
	struct mfi_analog_dev *dev;
	char name[32];
	int i;

	dev = devm_kzalloc(&client->dev, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	dev->client = client;
	mutex_init(&dev->lock);
	i2c_set_clientdata(client, dev);

	dev->proc_dir = proc_mkdir("analog", NULL);
	for (i = 0; i < MCP3424_NUM_CH; i++) {
		struct mcp3424_ch *c = &dev->ch[i];
		c->ch = i;
		c->enabled = true;
		c->continuous = false;
		c->rate_bits = 2;	/* 16-bit default */
		c->gain_bits = 0;	/* 1x gain default */
		c->dev = dev;

		if (dev->proc_dir) {
			snprintf(name, sizeof(name), "ai%d", i + 1);
			proc_create_data(name, 0444, dev->proc_dir, &proc_ai_ops, c);
			snprintf(name, sizeof(name), "gain%d", i + 1);
			proc_create_data(name, 0644, dev->proc_dir, &proc_gain_ops, c);
			snprintf(name, sizeof(name), "rate%d", i + 1);
			proc_create_data(name, 0644, dev->proc_dir, &proc_rate_ops, c);
			snprintf(name, sizeof(name), "mode%d", i + 1);
			proc_create_data(name, 0644, dev->proc_dir, &proc_mode_ops, c);
			snprintf(name, sizeof(name), "enabled%d", i + 1);
			proc_create_data(name, 0644, dev->proc_dir, &proc_enabled_ops, c);
		}
	}

	INIT_DELAYED_WORK(&dev->poll_work, mcp3424_poll_work);
	schedule_delayed_work(&dev->poll_work, msecs_to_jiffies(250));

	dev_info(&client->dev, "mfi-analog: MCP3424 4-ch ADC initialized @ 0x%02x\n",
		 client->addr);
	return 0;
}

static void mfi_analog_remove(struct i2c_client *client)
{
	struct mfi_analog_dev *dev = i2c_get_clientdata(client);
	cancel_delayed_work_sync(&dev->poll_work);
	if (dev->proc_dir)
		remove_proc_subtree("analog", NULL);
}

static const struct of_device_id mfi_analog_of_match[] = {
	{ .compatible = "ubnt,mfi-mcp3424" },
	{ }
};
MODULE_DEVICE_TABLE(of, mfi_analog_of_match);

static const struct i2c_device_id mfi_analog_id[] = {
	{ "mfi-mcp3424", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, mfi_analog_id);

static struct i2c_driver mfi_analog_driver = {
	.driver = {
		.name = "mfi-analog",
		.of_match_table = mfi_analog_of_match,
	},
	.probe = mfi_analog_probe,
	.remove = mfi_analog_remove,
	.id_table = mfi_analog_id,
};

module_i2c_driver(mfi_analog_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("OpenWrt mFi Contributors");
MODULE_DESCRIPTION("GPL driver for Ubiquiti mFi mPort MCP3424 I2C ADC");
