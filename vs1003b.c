#include <linux/module.h>
#include <linux/spi/spi.h>
#include <linux/gpio/consumer.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/of.h>

#define DRIVER_NAME "vs1003b"

/* VS1003B Opcodes and Registers */
#define VS_WRITE_COMMAND 0x02
#define SCI_MODE         0x00
#define SCI_CLOCKF       0x03
#define SCI_VOL          0x0B

/* Module Parameter for testing without hardware */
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

/* Helper to write a Command via XCS with a Timeout */
static int vs1003b_sci_write(struct vs1003b_dev *vs, u8 reg, u16 data)
{
    u8 buf[4] = { VS_WRITE_COMMAND, reg, data >> 8, data & 0xFF };
    int timeout_retries = 1000; /* Try 1000 times */
    
    /* Wait for DREQ to go HIGH, but give up if it takes too long */
    while (!gpiod_get_value(vs->dreq)) {
        if (--timeout_retries == 0) {
            dev_err(&vs->spi->dev, "FATAL: DREQ pin stuck LOW! Check wiring/power.\n");
            return -ETIMEDOUT;
        }
        usleep_range(100, 200); /* Sleep 100-200 microseconds between checks */
    }

    gpiod_set_value(vs->xcs, 0); /* Assert Command CS */
    spi_write(vs->spi, buf, 4);
    gpiod_set_value(vs->xcs, 1); /* De-assert Command CS */
    
    return 0;
}

/* Intercepts 'cat file.mp3 > /dev/vs1003b' and streams to XDCS */
static ssize_t vs1003b_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
    struct miscdevice *misc = file->private_data;
    struct vs1003b_dev *vs = container_of(misc, struct vs1003b_dev, miscdev);
    size_t bytes_written = 0;
    u8 chunk[32];
    size_t chunk_size;

    /* If testing without hardware, pretend we played the audio instantly */
    if (dummy_mode) return count;

    mutex_lock(&vs->lock);

    while (bytes_written < count) {
        chunk_size = min((size_t)32, count - bytes_written);
        
        if (copy_from_user(chunk, buf + bytes_written, chunk_size)) {
            mutex_unlock(&vs->lock);
            return -EFAULT;
        }

        /* Wait for DREQ. Use usleep to avoid soft-locking the CPU */
        while (!gpiod_get_value(vs->dreq)) {
            usleep_range(100, 200); 
        }

        gpiod_set_value(vs->xdcs, 0); /* Assert Data CS */
        spi_write(vs->spi, chunk, chunk_size);
        gpiod_set_value(vs->xdcs, 1); /* De-assert Data CS */

        bytes_written += chunk_size;
    }

    mutex_unlock(&vs->lock);
    return bytes_written;
}

/* Flushes the audio buffer when the file is closed */
static int vs1003b_release(struct inode *inode, struct file *file)
{
    struct miscdevice *misc = file->private_data;
    struct vs1003b_dev *vs = container_of(misc, struct vs1003b_dev, miscdev);
    u8 end_fill[32] = {0};
    int i;

    /* If testing without hardware, pretend we flushed the buffer */
    if (dummy_mode) return 0;

    mutex_lock(&vs->lock);
    for (i = 0; i < 64; i++) { /* 64 * 32 = 2048 bytes of zeros */
        while (!gpiod_get_value(vs->dreq)) {
            usleep_range(100, 200);
        }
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

static int vs1003b_probe(struct spi_device *spi)
{
    struct vs1003b_dev *vs;
    int ret;

    vs = devm_kzalloc(&spi->dev, sizeof(*vs), GFP_KERNEL);
    if (!vs) return -ENOMEM;

    vs->spi = spi;
    mutex_init(&vs->lock);
    spi_set_drvdata(spi, vs);

    /* Tell SPI subsystem NOT to use hardware CS, as we toggle XCS/XDCS manually */
    spi->mode = SPI_MODE_0 | SPI_NO_CS;
    spi_setup(spi);

    /* Grab GPIOs */
    vs->xreset = devm_gpiod_get(&spi->dev, "xreset", GPIOD_OUT_LOW);
    if (IS_ERR(vs->xreset)) return PTR_ERR(vs->xreset);

    vs->dreq = devm_gpiod_get(&spi->dev, "dreq", GPIOD_IN);
    if (IS_ERR(vs->dreq)) return PTR_ERR(vs->dreq);

    vs->xcs = devm_gpiod_get(&spi->dev, "xcs", GPIOD_OUT_HIGH);
    if (IS_ERR(vs->xcs)) return PTR_ERR(vs->xcs);

    vs->xdcs = devm_gpiod_get(&spi->dev, "xdcs", GPIOD_OUT_HIGH);
    if (IS_ERR(vs->xdcs)) return PTR_ERR(vs->xdcs);

    /* Hardware Reset Sequence */
    msleep(10);
    gpiod_set_value(vs->xreset, 1); 
    msleep(10);

    /* Check for Dummy Mode */
    if (dummy_mode) {
        dev_info(&spi->dev, "DUMMY MODE: Skipping hardware initialization.\n");
    } else {
        /* Standard VS1003 Init with error checking */
        if (vs1003b_sci_write(vs, SCI_MODE, 0x0800) < 0) {
            dev_err(&spi->dev, "Failed to initialize VS1003B. Aborting.\n");
            return -ENODEV;
        }
        vs1003b_sci_write(vs, SCI_CLOCKF, 0x9800); /* Clock multiplier */
        vs1003b_sci_write(vs, SCI_VOL, 0x2020);    /* Moderate volume */
    }

    /* Register Character Device */
    vs->miscdev.minor = MISC_DYNAMIC_MINOR;
    vs->miscdev.name = "vs1003b";
    vs->miscdev.fops = &vs1003b_fops;
    vs->miscdev.parent = &spi->dev;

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