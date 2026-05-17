#include <linux/module.h>
#include <linux/spi/spi.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/slab.h> /* Required for kzalloc/kfree */

#define DRIVER_NAME "vs1003b"

/* VS1003B Opcodes and Registers */
#define VS_WRITE_COMMAND 0x02
#define VS_READ_COMMAND  0x03
#define SCI_MODE         0x00
#define SCI_CLOCKF       0x03
#define SCI_DECODE_TIME  0x04
#define SCI_HDAT0        0x08
#define SCI_HDAT1        0x09
#define SCI_VOL          0x0B

/* Module Parameter for testing */
static bool dummy_mode = false;
module_param(dummy_mode, bool, 0644);
MODULE_PARM_DESC(dummy_mode, "Set to 1 to load driver without physical hardware");

struct vs1003b_dev {
    struct spi_device *spi;
    struct gpio_desc *xreset;
    struct gpio_desc *dreq;
    struct gpio_desc *xcs;
    struct gpio_desc *xdcs;
    struct miscdevice miscdev;
    struct mutex lock;
};

/* --- SPI SCI Helpers --- */

/* Helper to write a Command via XCS (DMA Safe & Timing Safe) */
static int vs1003b_sci_write(struct vs1003b_dev *vs, u8 reg, u16 data)
{
    u8 *buf;
    int timeout_retries = 1000;
    
    if (dummy_mode) return 0;

    buf = kzalloc(4, GFP_KERNEL);
    if (!buf) return -ENOMEM;

    buf[0] = VS_WRITE_COMMAND;
    buf[1] = reg;
    buf[2] = data >> 8;
    buf[3] = data & 0xFF;
    
    while (!gpiod_get_value(vs->dreq)) {
        if (--timeout_retries == 0) {
            dev_err(&vs->spi->dev, "FATAL: DREQ pin stuck LOW!\n");
            kfree(buf);
            return -ETIMEDOUT;
        }
        usleep_range(100, 200); 
    }

    gpiod_set_value(vs->xcs, 0); /* Assert Command CS */
    spi_write(vs->spi, buf, 4);
    gpiod_set_value(vs->xcs, 1); /* De-assert Command CS */
    
    usleep_range(10, 20); /* Let chip pull DREQ low */
    
    kfree(buf);
    return 0;
}

/* Helper to read a 16-bit register via XCS (Full-Duplex DMA Safe) */
static u16 vs1003b_sci_read(struct vs1003b_dev *vs, u8 reg)
{
    u8 *buf;
    struct spi_transfer t;
    struct spi_message m;
    u16 data = 0;
    int timeout = 1000;

    if (dummy_mode) return 0xABCD;

    buf = kzalloc(8, GFP_KERNEL); 
    if (!buf) return 0;

    buf[0] = VS_READ_COMMAND; 
    buf[1] = reg;
    buf[2] = 0xFF; 
    buf[3] = 0xFF; 

    while (!gpiod_get_value(vs->dreq)) {
        if (--timeout == 0) {
            kfree(buf);
            return 0;
        }
        usleep_range(100, 200);
    }

    spi_message_init(&m);
    memset(&t, 0, sizeof(t));
    t.tx_buf = &buf[0];
    t.rx_buf = &buf[4]; 
    t.len = 4;
    spi_message_add_tail(&t, &m);

    gpiod_set_value(vs->xcs, 0); /* Assert Command CS */
    spi_sync(vs->spi, &m);
    gpiod_set_value(vs->xcs, 1); /* De-assert Command CS */

    data = (buf[6] << 8) | buf[7];

    kfree(buf);
    return data;
}

/* --- File Operations (Streaming) --- */

static ssize_t vs1003b_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
    struct miscdevice *misc = file->private_data;
    struct vs1003b_dev *vs = container_of(misc, struct vs1003b_dev, miscdev);
    size_t bytes_written = 0;
    u8 chunk[32];
    size_t chunk_size;

    if (dummy_mode) return count;

    mutex_lock(&vs->lock);

    while (bytes_written < count) {
        chunk_size = min((size_t)32, count - bytes_written);
        
        if (copy_from_user(chunk, buf + bytes_written, chunk_size)) {
            mutex_unlock(&vs->lock);
            return -EFAULT;
        }

        while (!gpiod_get_value(vs->dreq)) usleep_range(100, 200); 

        gpiod_set_value(vs->xdcs, 0); 
        spi_write(vs->spi, chunk, chunk_size);
        gpiod_set_value(vs->xdcs, 1); 

        bytes_written += chunk_size;
    }

    mutex_unlock(&vs->lock);
    return bytes_written;
}

static int vs1003b_release(struct inode *inode, struct file *file)
{
    struct miscdevice *misc = file->private_data;
    struct vs1003b_dev *vs = container_of(misc, struct vs1003b_dev, miscdev);
    u8 end_fill[32] = {0};
    int i;

    if (dummy_mode) return 0;

    mutex_lock(&vs->lock);
    for (i = 0; i < 64; i++) { 
        while (!gpiod_get_value(vs->dreq)) usleep_range(100, 200);
        gpiod_set_value(vs->xdcs, 0);
        spi_write(vs->spi, end_fill, 32);
        gpiod_set_value(vs->xdcs, 1);
    }
    mutex_unlock(&vs->lock);
    return 0;
}

static const struct file_operations vs1003b_fops = {
    .owner = THIS_MODULE,
    .write = vs1003b_write,
    .release = vs1003b_release,
};

/* --- Sysfs Controls --- */

static ssize_t hdat_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct miscdevice *misc = dev_get_drvdata(dev);
    struct vs1003b_dev *vs = container_of(misc, struct vs1003b_dev, miscdev);
    u16 hdat0, hdat1, time;

    mutex_lock(&vs->lock);
    hdat0 = vs1003b_sci_read(vs, SCI_HDAT0);
    hdat1 = vs1003b_sci_read(vs, SCI_HDAT1);
    time = vs1003b_sci_read(vs, SCI_DECODE_TIME);
    mutex_unlock(&vs->lock);

    return sysfs_emit(buf, "HDAT1: 0x%04X, HDAT0: 0x%04X, Play Time: %d sec\n", hdat1, hdat0, time);
}
static DEVICE_ATTR_RO(hdat);

static ssize_t volume_show(struct device *dev, struct device_attribute *attr, char *buf)
{
    struct miscdevice *misc = dev_get_drvdata(dev);
    struct vs1003b_dev *vs = container_of(misc, struct vs1003b_dev, miscdev);
    u16 vol_reg;
    u8 left_atten;
    int vol_percent;

    mutex_lock(&vs->lock);
    vol_reg = vs1003b_sci_read(vs, SCI_VOL);
    mutex_unlock(&vs->lock);
    
    left_atten = (vol_reg >> 8) & 0xFF;
    vol_percent = 100 - ((left_atten * 100) / 254);
    
    return sysfs_emit(buf, "Raw: 0x%04X, Volume: %d%%\n", vol_reg, vol_percent);
}

static ssize_t volume_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
    struct miscdevice *misc = dev_get_drvdata(dev);
    struct vs1003b_dev *vs = container_of(misc, struct vs1003b_dev, miscdev);
    unsigned int vol_percent;
    u8 attenuation;
    u16 vol_reg;

    if (kstrtouint(buf, 10, &vol_percent) < 0 || vol_percent > 100)
        return -EINVAL;

    attenuation = 254 - ((vol_percent * 254) / 100);
    vol_reg = (attenuation << 8) | attenuation; 

    mutex_lock(&vs->lock);
    if (!dummy_mode) vs1003b_sci_write(vs, SCI_VOL, vol_reg);
    mutex_unlock(&vs->lock);

    return count;
}
static DEVICE_ATTR_RW(volume);

static struct attribute *vs1003b_attrs[] = {
    &dev_attr_hdat.attr,
    &dev_attr_volume.attr,
    NULL,
};
ATTRIBUTE_GROUPS(vs1003b);

/* --- Probe and Remove --- */

static int vs1003b_probe(struct spi_device *spi)
{
    struct vs1003b_dev *vs;
    int ret;

    vs = devm_kzalloc(&spi->dev, sizeof(*vs), GFP_KERNEL);
    if (!vs) return -ENOMEM;

    vs->spi = spi;
    mutex_init(&vs->lock);
    spi_set_drvdata(spi, vs);

    spi->mode = SPI_MODE_0 | SPI_NO_CS;
    spi_setup(spi);

    vs->xreset = devm_gpiod_get(&spi->dev, "xreset", GPIOD_OUT_LOW);
    if (IS_ERR(vs->xreset)) return PTR_ERR(vs->xreset);

    vs->dreq = devm_gpiod_get(&spi->dev, "dreq", GPIOD_IN);
    if (IS_ERR(vs->dreq)) return PTR_ERR(vs->dreq);

    vs->xcs = devm_gpiod_get(&spi->dev, "xcs", GPIOD_OUT_HIGH);
    if (IS_ERR(vs->xcs)) return PTR_ERR(vs->xcs);

    vs->xdcs = devm_gpiod_get(&spi->dev, "xdcs", GPIOD_OUT_HIGH);
    if (IS_ERR(vs->xdcs)) return PTR_ERR(vs->xdcs);

    msleep(10);
    gpiod_set_value(vs->xreset, 1); 
    msleep(10);

    if (dummy_mode) {
        dev_info(&spi->dev, "DUMMY MODE: Skipping hardware initialization.\n");
    } else {
        if (vs1003b_sci_write(vs, SCI_MODE, 0x0800) < 0) {
            dev_err(&spi->dev, "Failed to initialize VS1003B. Aborting.\n");
            return -ENODEV;
        }
        msleep(2);
        vs1003b_sci_write(vs, SCI_CLOCKF, 0x9800); 
        msleep(2);
        vs1003b_sci_write(vs, SCI_VOL, 0x2020);    
    }

    vs->miscdev.minor = MISC_DYNAMIC_MINOR;
    vs->miscdev.name = "vs1003b";
    vs->miscdev.fops = &vs1003b_fops;
    vs->miscdev.parent = &spi->dev;
    vs->miscdev.groups = vs1003b_groups;

    ret = misc_register(&vs->miscdev);
    if (ret) {
        dev_err(&spi->dev, "Failed to register misc device\n");
        return ret;
    }

    dev_info(&spi->dev, "VS1003B streaming driver loaded! Output to /dev/vs1003b\n");
    return 0;
}

static void vs1003b_remove(struct spi_device *spi)
{
    struct vs1003b_dev *vs = spi_get_drvdata(spi);
    misc_deregister(&vs->miscdev);
    dev_info(&spi->dev, "VS1003B removed.\n");
}

static const struct of_device_id vs1003b_dt_ids[] = {
    { .compatible = "vlsi,vs1003b" },
    { }
};
MODULE_DEVICE_TABLE(of, vs1003b_dt_ids);

static struct spi_driver vs1003b_driver = {
    .driver = {
        .name = DRIVER_NAME,
        .of_match_table = vs1003b_dt_ids,
    },
    .probe = vs1003b_probe,
    .remove = vs1003b_remove,
};

module_spi_driver(vs1003b_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("vijayexen");
MODULE_DESCRIPTION("SPI Streaming Driver for VS1003B Audio Codec");