// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * mfi-gpio.c - Open-source GPL driver for Ubiquiti mFi mPort & mPort Serial I/O
 *
 * 1. mPort (M2M, compatible = "ubnt,mfi-mport-gpio"):
 *    - 24-bit daisy-chained 74HC595 shift register:
 *        DATA = GPIO 7, CLK = GPIO 27, LATCH = GPIO 26
 *      Controls 5 digital/voltage outputs (0/5/12/24V), 3 port power rails
 *      (0/12/24V), and status LEDs (Blue = bit 1, Amber = bit 20).
 *    - 5 digital inputs with IRQ edge counters:
 *        GPIOs 18, 19, 20, 21, 16
 *    - Exposes /proc/gpio/{sr_val,output_*,input_*,counter_*} and /proc/led/status
 *
 * 2. mPort Serial (M2S, compatible = "ubnt,mfi-m2s-gpio"):
 *    - RS232 / RS485 transceiver mode & termination control on GPIOs
 *      14, 26, 15, 16, 19, 18, 20
 *    - Exposes /proc/gpio/m2s_{uartModePort,termination,uartEnable}
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/interrupt.h>
#include <linux/delay.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/gpio/consumer.h>

#define M2M_NUM_OUTPUTS		8
#define M2M_NUM_INPUTS		5
#define M2M_LED_BLUE_BIT	BIT(1)
#define M2M_LED_AMBER_BIT	BIT(20)

struct m2m_out_spec {
	const char *name;
	u32 mask;
	int bit_24v;
	int bit_12v;
	int bit_5v;		/* -1 if 5V unsupported (power rails) */
};

/* Verified hardware shift-register bit mapping for Ubiquiti mPort (M2M) */
static const struct m2m_out_spec m2m_outputs[M2M_NUM_OUTPUTS] = {
	{ "output11",     0x00007000, 14, 13, 12 },
	{ "output21",     0x00080011, 19,  4,  0 },
	{ "output12",     0x00400028, 22,  5,  3 },
	{ "output22",     0x00028040, 17,  6, 15 },
	{ "output13",     0x00000b00,  9, 11,  8 },
	{ "outputpower1", 0x00010004,  2, 16, -1 },
	{ "outputpower2", 0x00240000, 21, 18, -1 },
	{ "outputpower3", 0x00000480,  7, 10, -1 },
};

static const char * const m2m_input_names[M2M_NUM_INPUTS] = {
	"input11", "input21", "input12", "input22", "input13"
};

struct m2m_gpio_dev;

struct m2m_channel_ctx {
	struct m2m_gpio_dev *dev;
	int idx;
};

struct m2m_gpio_dev {
	struct gpio_desc *sr_data;
	struct gpio_desc *sr_clk;
	struct gpio_desc *sr_latch;
	struct gpio_descs *inputs;
	struct mutex lock;
	u32 sr_val;
	int led_status;
	atomic_t counters[M2M_NUM_INPUTS];
	struct m2m_channel_ctx out_ctx[M2M_NUM_OUTPUTS];
	struct m2m_channel_ctx in_ctx[M2M_NUM_INPUTS];
	struct proc_dir_entry *proc_gpio;
	struct proc_dir_entry *proc_led;
};

struct m2s_gpio_dev {
	/* Order from DTS: GPIO 14, 26, 15, 16, 19, 18, 20 */
	struct gpio_descs *mode_gpios;
	struct mutex lock;
	int uart_mode;		/* 0 = RS232, 1 = RS485 */
	bool termination;
	bool enabled;
	struct proc_dir_entry *proc_gpio;
};

static void m2m_shift_write_locked(struct m2m_gpio_dev *dev, u32 val)
{
	int bit;

	gpiod_set_value(dev->sr_clk, 0);
	gpiod_set_value(dev->sr_latch, 0);

	for (bit = 23; bit >= 0; bit--) {
		gpiod_set_value(dev->sr_data, (val >> bit) & 1);
		gpiod_set_value(dev->sr_clk, 1);
		udelay(1);
		gpiod_set_value(dev->sr_clk, 0);
	}

	gpiod_set_value(dev->sr_latch, 1);
	udelay(1);
	gpiod_set_value(dev->sr_latch, 0);
	dev->sr_val = val;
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

/* M2M output voltage proc (0, 5, 12, 24) */
static int proc_m2m_out_show(struct seq_file *m, void *v)
{
	struct m2m_channel_ctx *ctx = m->private;
	const struct m2m_out_spec *sp = &m2m_outputs[ctx->idx];
	u32 val;
	int volts = 0;

	mutex_lock(&ctx->dev->lock);
	val = ctx->dev->sr_val;
	mutex_unlock(&ctx->dev->lock);

	if (val & BIT(sp->bit_24v))
		volts = 24;
	else if (val & BIT(sp->bit_12v))
		volts = 12;
	else if (sp->bit_5v >= 0 && (val & BIT(sp->bit_5v)))
		volts = 5;

	seq_printf(m, "%d\n", volts);
	return 0;
}

static int proc_m2m_out_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_m2m_out_show, pde_data(inode));
}

static ssize_t proc_m2m_out_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct m2m_channel_ctx *ctx = pde_data(file_inode(file));
	const struct m2m_out_spec *sp = &m2m_outputs[ctx->idx];
	long volts;
	u32 val;
	int ret = parse_long_user(ubuf, count, &volts);
	if (ret)
		return ret;

	mutex_lock(&ctx->dev->lock);
	val = ctx->dev->sr_val & ~sp->mask;
	if (volts == 24) {
		val |= BIT(sp->bit_24v);
	} else if (volts == 12) {
		val |= BIT(sp->bit_12v);
	} else if (volts == 5 && sp->bit_5v >= 0) {
		val |= BIT(sp->bit_5v);
	} else if (volts != 0) {
		mutex_unlock(&ctx->dev->lock);
		return -EINVAL;
	}
	m2m_shift_write_locked(ctx->dev, val);
	mutex_unlock(&ctx->dev->lock);
	return count;
}

static const struct proc_ops proc_m2m_out_ops = {
	.proc_open    = proc_m2m_out_open,
	.proc_read    = seq_read,
	.proc_write   = proc_m2m_out_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* M2M raw shift register value */
static int proc_sr_show(struct seq_file *m, void *v)
{
	struct m2m_gpio_dev *dev = m->private;
	seq_printf(m, "0x%06x\n", dev->sr_val & 0xffffff);
	return 0;
}

static int proc_sr_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_sr_show, pde_data(inode));
}

static ssize_t proc_sr_write(struct file *file, const char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	struct m2m_gpio_dev *dev = pde_data(file_inode(file));
	long val;
	int ret = parse_long_user(ubuf, count, &val);
	if (ret)
		return ret;

	mutex_lock(&dev->lock);
	m2m_shift_write_locked(dev, (u32)val & 0xffffff);
	mutex_unlock(&dev->lock);
	return count;
}

static const struct proc_ops proc_sr_ops = {
	.proc_open    = proc_sr_open,
	.proc_read    = seq_read,
	.proc_write   = proc_sr_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* M2M shift-register status LEDs: 0=off, 1=blue, 2=amber, 3=both */
static int proc_led_show(struct seq_file *m, void *v)
{
	struct m2m_gpio_dev *dev = m->private;
	seq_printf(m, "%d\n", dev->led_status);
	return 0;
}

static int proc_led_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_led_show, pde_data(inode));
}

static ssize_t proc_led_write(struct file *file, const char __user *ubuf,
			      size_t count, loff_t *ppos)
{
	struct m2m_gpio_dev *dev = pde_data(file_inode(file));
	long st;
	u32 val;
	int ret = parse_long_user(ubuf, count, &st);
	if (ret)
		return ret;

	mutex_lock(&dev->lock);
	val = dev->sr_val & ~(M2M_LED_BLUE_BIT | M2M_LED_AMBER_BIT);
	if (st == 1 || st == 3)
		val |= M2M_LED_BLUE_BIT;
	if (st == 2 || st == 3)
		val |= M2M_LED_AMBER_BIT;
	dev->led_status = (int)st;
	m2m_shift_write_locked(dev, val);
	mutex_unlock(&dev->lock);
	return count;
}

static const struct proc_ops proc_led_ops = {
	.proc_open    = proc_led_open,
	.proc_read    = seq_read,
	.proc_write   = proc_led_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

/* M2M digital inputs & counters */
static int proc_m2m_in_show(struct seq_file *m, void *v)
{
	struct m2m_channel_ctx *ctx = m->private;
	int val = gpiod_get_value(ctx->dev->inputs->desc[ctx->idx]);
	seq_printf(m, "%d\n", val ? 1 : 0);
	return 0;
}

static int proc_m2m_in_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_m2m_in_show, pde_data(inode));
}

static const struct proc_ops proc_m2m_in_ops = {
	.proc_open    = proc_m2m_in_open,
	.proc_read    = seq_read,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int proc_m2m_cnt_show(struct seq_file *m, void *v)
{
	struct m2m_channel_ctx *ctx = m->private;
	seq_printf(m, "%d\n", atomic_read(&ctx->dev->counters[ctx->idx]));
	return 0;
}

static int proc_m2m_cnt_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_m2m_cnt_show, pde_data(inode));
}

static ssize_t proc_m2m_cnt_write(struct file *file, const char __user *ubuf,
				  size_t count, loff_t *ppos)
{
	struct m2m_channel_ctx *ctx = pde_data(file_inode(file));
	long val;
	int ret = parse_long_user(ubuf, count, &val);
	if (ret)
		return ret;
	atomic_set(&ctx->dev->counters[ctx->idx], (int)val);
	return count;
}

static const struct proc_ops proc_m2m_cnt_ops = {
	.proc_open    = proc_m2m_cnt_open,
	.proc_read    = seq_read,
	.proc_write   = proc_m2m_cnt_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static irqreturn_t m2m_counter_isr(int irq, void *data)
{
	struct m2m_channel_ctx *ctx = data;
	atomic_inc(&ctx->dev->counters[ctx->idx]);
	return IRQ_HANDLED;
}

static int mfi_m2m_probe(struct platform_device *pdev)
{
	struct device *d = &pdev->dev;
	struct m2m_gpio_dev *dev;
	char name[32];
	int i, irq;

	dev = devm_kzalloc(d, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	mutex_init(&dev->lock);
	dev->sr_data = devm_gpiod_get(d, "sr-data", GPIOD_OUT_LOW);
	if (IS_ERR(dev->sr_data))
		return PTR_ERR(dev->sr_data);
	dev->sr_clk = devm_gpiod_get(d, "sr-clk", GPIOD_OUT_LOW);
	if (IS_ERR(dev->sr_clk))
		return PTR_ERR(dev->sr_clk);
	dev->sr_latch = devm_gpiod_get(d, "sr-latch", GPIOD_OUT_LOW);
	if (IS_ERR(dev->sr_latch))
		return PTR_ERR(dev->sr_latch);

	dev->inputs = devm_gpiod_get_array_optional(d, "input", GPIOD_IN);
	if (IS_ERR(dev->inputs))
		return PTR_ERR(dev->inputs);

	platform_set_drvdata(pdev, dev);

	/* Default LED = Blue ON */
	dev->led_status = 1;
	m2m_shift_write_locked(dev, M2M_LED_BLUE_BIT);

	dev->proc_gpio = proc_mkdir("gpio", NULL);
	dev->proc_led = proc_mkdir("led", NULL);

	if (dev->proc_gpio) {
		proc_create_data("sr_val", 0644, dev->proc_gpio, &proc_sr_ops, dev);
		for (i = 0; i < M2M_NUM_OUTPUTS; i++) {
			dev->out_ctx[i].dev = dev;
			dev->out_ctx[i].idx = i;
			proc_create_data(m2m_outputs[i].name, 0644,
					 dev->proc_gpio, &proc_m2m_out_ops,
					 &dev->out_ctx[i]);
		}
		if (dev->inputs) {
			for (i = 0; i < dev->inputs->ndescs && i < M2M_NUM_INPUTS; i++) {
				dev->in_ctx[i].dev = dev;
				dev->in_ctx[i].idx = i;
				atomic_set(&dev->counters[i], 0);
				proc_create_data(m2m_input_names[i], 0444,
						 dev->proc_gpio, &proc_m2m_in_ops,
						 &dev->in_ctx[i]);
				snprintf(name, sizeof(name), "counter%d", i + 1);
				proc_create_data(name, 0644, dev->proc_gpio,
						 &proc_m2m_cnt_ops, &dev->in_ctx[i]);
				irq = gpiod_to_irq(dev->inputs->desc[i]);
				if (irq > 0) {
					int ret = devm_request_irq(d, irq, m2m_counter_isr,
								   IRQF_TRIGGER_RISING,
								   m2m_input_names[i],
								   &dev->in_ctx[i]);
					if (ret)
						dev_warn(d, "mfi-gpio: failed IRQ %d for %s (%d)\n",
							 irq, m2m_input_names[i], ret);
				}
			}
		}
	}

	if (dev->proc_led)
		proc_create_data("status", 0644, dev->proc_led, &proc_led_ops, dev);

	dev_info(d, "mfi-gpio: mPort M2M 24-bit shift register & %u inputs ready\n",
		 dev->inputs ? dev->inputs->ndescs : 0);
	return 0;
}

static void mfi_m2m_remove(struct platform_device *pdev)
{
	struct m2m_gpio_dev *dev = platform_get_drvdata(pdev);
	if (dev->proc_gpio)
		remove_proc_subtree("gpio", NULL);
	if (dev->proc_led)
		remove_proc_subtree("led", NULL);
}

static const struct of_device_id mfi_m2m_of_match[] = {
	{ .compatible = "ubnt,mfi-mport-gpio" },
	{ }
};
MODULE_DEVICE_TABLE(of, mfi_m2m_of_match);

static struct platform_driver mfi_m2m_driver = {
	.driver = {
		.name = "mfi-mport-gpio",
		.of_match_table = mfi_m2m_of_match,
	},
	.probe = mfi_m2m_probe,
	.remove = mfi_m2m_remove,
};

/* ---------------- mPort Serial (M2S) RS232/RS485 GPIO control ---------------- */

static void m2s_apply_mode_locked(struct m2s_gpio_dev *dev)
{
	/* mode_gpios order: [0]=14, [1]=26, [2]=15, [3]=16, [4]=19, [5]=18, [6]=20 */
	if (!dev->mode_gpios || dev->mode_gpios->ndescs < 7)
		return;

	if (dev->uart_mode == 0) {
		/* RS232 */
		gpiod_set_value(dev->mode_gpios->desc[0], 1);
		gpiod_set_value(dev->mode_gpios->desc[1], 1);
		gpiod_set_value(dev->mode_gpios->desc[2], 0);
		gpiod_set_value(dev->mode_gpios->desc[3], 0);
		gpiod_set_value(dev->mode_gpios->desc[4], 1);
		gpiod_set_value(dev->mode_gpios->desc[5], 1);
		gpiod_set_value(dev->mode_gpios->desc[6], 0);
	} else {
		/* RS485 */
		gpiod_set_value(dev->mode_gpios->desc[0], 0);
		gpiod_set_value(dev->mode_gpios->desc[1], 0);
		gpiod_set_value(dev->mode_gpios->desc[2], 0);
		gpiod_set_value(dev->mode_gpios->desc[3], 0);
		gpiod_set_value(dev->mode_gpios->desc[4], dev->termination ? 1 : 0);
		gpiod_set_value(dev->mode_gpios->desc[5], dev->termination ? 1 : 0);
		gpiod_set_value(dev->mode_gpios->desc[6], 0);
	}
}

static int proc_m2s_mode_show(struct seq_file *m, void *v)
{
	struct m2s_gpio_dev *dev = m->private;
	seq_printf(m, "%s\n", dev->uart_mode == 0 ? "RS232" : "RS485");
	return 0;
}

static int proc_m2s_mode_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_m2s_mode_show, pde_data(inode));
}

static ssize_t proc_m2s_mode_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct m2s_gpio_dev *dev = pde_data(file_inode(file));
	char kbuf[32];
	size_t len = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	mutex_lock(&dev->lock);
	if (strstr(kbuf, "485") || kbuf[0] == '1')
		dev->uart_mode = 1;
	else
		dev->uart_mode = 0;
	m2s_apply_mode_locked(dev);
	mutex_unlock(&dev->lock);
	return count;
}

static const struct proc_ops proc_m2s_mode_ops = {
	.proc_open    = proc_m2s_mode_open,
	.proc_read    = seq_read,
	.proc_write   = proc_m2s_mode_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int proc_m2s_term_show(struct seq_file *m, void *v)
{
	struct m2s_gpio_dev *dev = m->private;
	seq_printf(m, "%s\n", dev->termination ? "true" : "false");
	return 0;
}

static int proc_m2s_term_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_m2s_term_show, pde_data(inode));
}

static ssize_t proc_m2s_term_write(struct file *file, const char __user *ubuf,
				   size_t count, loff_t *ppos)
{
	struct m2s_gpio_dev *dev = pde_data(file_inode(file));
	char kbuf[16];
	size_t len = min(count, sizeof(kbuf) - 1);

	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	mutex_lock(&dev->lock);
	dev->termination = (strstr(kbuf, "true") != NULL || kbuf[0] == '1');
	m2s_apply_mode_locked(dev);
	mutex_unlock(&dev->lock);
	return count;
}

static const struct proc_ops proc_m2s_term_ops = {
	.proc_open    = proc_m2s_term_open,
	.proc_read    = seq_read,
	.proc_write   = proc_m2s_term_write,
	.proc_lseek   = seq_lseek,
	.proc_release = single_release,
};

static int mfi_m2s_probe(struct platform_device *pdev)
{
	struct device *d = &pdev->dev;
	struct m2s_gpio_dev *dev;

	dev = devm_kzalloc(d, sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	mutex_init(&dev->lock);
	dev->mode_gpios = devm_gpiod_get_array(d, "mode", GPIOD_OUT_LOW);
	if (IS_ERR(dev->mode_gpios))
		return PTR_ERR(dev->mode_gpios);

	platform_set_drvdata(pdev, dev);
	dev->uart_mode = 0;
	m2s_apply_mode_locked(dev);

	dev->proc_gpio = proc_mkdir("gpio", NULL);
	if (dev->proc_gpio) {
		proc_create_data("m2s_uartModePort", 0644, dev->proc_gpio,
				 &proc_m2s_mode_ops, dev);
		proc_create_data("m2s_termination", 0644, dev->proc_gpio,
				 &proc_m2s_term_ops, dev);
	}

	dev_info(d, "mfi-gpio: mPort Serial M2S transceiver control ready\n");
	return 0;
}

static void mfi_m2s_remove(struct platform_device *pdev)
{
	struct m2s_gpio_dev *dev = platform_get_drvdata(pdev);
	if (dev->proc_gpio)
		remove_proc_subtree("gpio", NULL);
}

static const struct of_device_id mfi_m2s_of_match[] = {
	{ .compatible = "ubnt,mfi-m2s-gpio" },
	{ }
};
MODULE_DEVICE_TABLE(of, mfi_m2s_of_match);

static struct platform_driver mfi_m2s_driver = {
	.driver = {
		.name = "mfi-m2s-gpio",
		.of_match_table = mfi_m2s_of_match,
	},
	.probe = mfi_m2s_probe,
	.remove = mfi_m2s_remove,
};

static int __init mfi_gpio_init(void)
{
	int ret = platform_driver_register(&mfi_m2m_driver);
	if (ret)
		return ret;
	ret = platform_driver_register(&mfi_m2s_driver);
	if (ret)
		platform_driver_unregister(&mfi_m2m_driver);
	return ret;
}

static void __exit mfi_gpio_exit(void)
{
	platform_driver_unregister(&mfi_m2s_driver);
	platform_driver_unregister(&mfi_m2m_driver);
}

module_init(mfi_gpio_init);
module_exit(mfi_gpio_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("OpenWrt mFi Contributors");
MODULE_DESCRIPTION("GPL driver for Ubiquiti mFi mPort (M2M) and mPort Serial (M2S) GPIO");
