#include <linux/module.h>
#include <linux/spi/spi.h>
#include <linux/fb.h>
#include <linux/of_gpio.h>
#include <linux/delay.h>

#define PCD8544_YRES	48
#define PCD8544_XRES	84

#define PCD8544_LINE_HEIGHT	8
#define PCD8544_LINE_LENGTH	PCD8544_XRES
#define PCD8544_LINES		(PCD8544_YRES / PCD8544_LINE_HEIGHT)
#define PCD8544_BUFFER		(PCD8544_XRES * PCD8544_YRES)

#define CMD_INIT_START	0b00100001
#define CMD_VOP		0b10111000
#define CMD_BIAS	0b00010100
#define CMD_INIT_EXIT	0b00100000
#define CMD_MODE_NORMAL	0b00001100
#define CMD_RESET_XY	0b10000000

struct pcd8544_info {
	unsigned char *buffer;
	unsigned char *cache;
	struct spi_device *spi;
	int reset_gpio;
	int dc_gpio;
	int backlight_gpio;
	u32 refresh_rate;
};

static struct fb_fix_screeninfo pcd8544_fb_fix = {
	.id		= "PCD8544",
	.type		= FB_TYPE_PACKED_PIXELS,
	.visual		= FB_VISUAL_MONO10,
	.xpanstep	= 0,
	.ypanstep	= 0,
	.ywrapstep	= 0,
	.line_length	= PCD8544_XRES,
	.accel		= FB_ACCEL_NONE,
};

static struct fb_var_screeninfo pcd8544_fb_var = {
	.xres		= PCD8544_XRES,
	.yres		= PCD8544_YRES,
	.xres_virtual	= PCD8544_XRES,
	.yres_virtual	= PCD8544_YRES,
	.bits_per_pixel	= 8,
	.grayscale	= 1,
	.red		= {0, 1, 0},
	.green		= {0, 1, 0},
	.blue		= {0, 1, 0},
	.left_margin	= 0,
	.right_margin	= 0,
	.upper_margin	= 0,
	.lower_margin	= 0,
	.vmode		= FB_VMODE_NONINTERLACED,
};

static void pcd8544_update(struct pcd8544_info *priv)
{
	int line, col, row;
	uint8_t buffer[] = {CMD_RESET_XY};

	gpio_set_value(priv->dc_gpio, 0);
	spi_write(priv->spi, buffer, 1);
	gpio_set_value(priv->dc_gpio, 1);

	for (line = 0; line < PCD8544_LINES; line++) {
		for (col = 0; col < PCD8544_XRES; col++) {
			uint32_t array_idx = line * PCD8544_XRES + col;
			priv->cache[array_idx] = 0;

			for (row = 0; row < 8; row++) {
				uint8_t byte =
					priv->buffer[(8 * line + row) *
						     PCD8544_LINE_LENGTH + col];
				priv->cache[array_idx] |= (byte > 0) << row;
			}
		}
	}

	spi_write(priv->spi, priv->cache, 504);
}

static void pcd8544_deferred_io(struct fb_info *info,
				struct list_head *pagelist)
{
	pcd8544_update(info->par);
}

static void pcd8544_init(struct spi_device *spi, struct pcd8544_info *info)
{
	uint8_t buffer[] = {
		CMD_INIT_START,
		CMD_VOP,
		CMD_BIAS,
		CMD_INIT_EXIT,
		CMD_MODE_NORMAL};

	gpio_set_value(info->reset_gpio, 1);
	udelay(100);
	gpio_set_value(info->reset_gpio, 0);
	udelay(100);
	gpio_set_value(info->reset_gpio, 1);
	udelay(100);

	gpio_set_value(info->dc_gpio, 0);
	spi_write(spi, buffer, 5);
	gpio_set_value(info->dc_gpio, 1);
}

static ssize_t pcd8544_write(struct fb_info *info, const char __user *buf,
	size_t count, loff_t *ppos)
{
	ssize_t rv = fb_sys_write(info, buf, count, ppos);
	schedule_delayed_work(&info->deferred_work, info->fbdefio->delay);

	return rv;
}

static void pcd8544_fillrect(struct fb_info *info, 
	const struct fb_fillrect *rect)
{
	sys_fillrect(info, rect);
	schedule_delayed_work(&info->deferred_work, info->fbdefio->delay);
}

static void pcd8544_copyarea(struct fb_info *info, 
	const struct fb_copyarea *region)
{
	sys_copyarea(info, region);
	schedule_delayed_work(&info->deferred_work, info->fbdefio->delay);
}

static void pcd8544_imageblit(struct fb_info *info, 
	const struct fb_image *image)
{
	sys_imageblit(info, image);
	schedule_delayed_work(&info->deferred_work, info->fbdefio->delay);
}

static void request_gpio(const char *name, const char *desc, int *gpio, 
	const struct device *dev, const struct device_node *node)
{
	*gpio = of_get_named_gpio(node, name, 0);
	if (gpio_is_valid(*gpio)) {
		err = devm_gpio_request(dev, *gpio, desc);
		if (err) {
			dev_err(dev, "Couldn't get GPIO for %s.\n", desc);
			return 0;
		}
	}

	return *gpio;
}

static struct fb_ops pcd8544_fb_ops = {
	.owner		= THIS_MODULE,
	.fb_read	= fb_sys_read,
	.fb_write	= pcd8544_write,
	.fb_fillrect	= pcd8544_fillrect,
	.fb_copyarea	= pcd8544_copyarea,
	.fb_imageblit	= pcd8544_imageblit
};

static int pcd8544_probe(struct spi_device *spi)
{
	int err;
	struct pcd8544_info *priv;
	struct fb_info *fbdev;
	struct device_node *node;
	struct fb_deferred_io *defio;

	node = spi->dev.of_node;
	if (!node) {
		dev_err(&spi->dev, "Device Tree node not found.\n");
		return -ENODEV;
	}

	defio = devm_kzalloc(&spi->dev, sizeof(struct fb_deferred_io),
			     GFP_KERNEL);
	if (!defio) {
		dev_err(&spi->dev, "Couldn't allocate memory.\n");
		return -ENOMEM;
	}

	fbdev = framebuffer_alloc(sizeof(struct pcd8544_info), &spi->dev);
	if (!fbdev) {
		dev_err(&spi->dev, "Couldn't allocate framebuffer.\n");
		return -ENODEV;
	}

	priv = fbdev->par;
	priv->spi = spi;

	spi_set_drvdata(spi, priv);

	
	request_gpio("reset-gpios", "PCD8544 Reset", &priv->rest_gpio, 
		&spi->dev, node);
	request_gpio("dc-gpios", "PCD8544 D/C", &priv->rest_gpio, &spi->dev,
		node);

	priv->dc_gpio = of_get_named_gpio(node, "dc-gpios", 0);
	if (gpio_is_valid(priv->dc_gpio)) {
		err = devm_gpio_request(&spi->dev, priv->dc_gpio,
					"PCD8544 D/C");
		if (err) {
			dev_err(&spi->dev, "Couldn't get D/C GPIO.\n");
			goto free_fb;
		}
	}

	priv->backlight_gpio = of_get_named_gpio(node, "backlight-gpios", 0);
	if (gpio_is_valid(priv->backlight_gpio)) {
		err = devm_gpio_request(&spi->dev, priv->backlight_gpio,
					"PCD8544 Backlight");
		if (err) {
			dev_err(&spi->dev, "Couldn't get backlight GPIO.\n");
			goto free_fb;
		}
	}

	err = of_property_read_u32(node, "pcd8544,refreshrate",
			    &priv->refresh_rate);
	if (err) {
		dev_err(&spi->dev, "Missing \"pcd8544,refreshrate\" in DT.\n");
		goto free_fb;
	}

	priv->buffer = (unsigned char *) get_zeroed_page(GFP_KERNEL);
	if (!priv->buffer) {
		dev_err(&spi->dev, "Couldn't allocate memory for buffer.\n");
		err = -ENOMEM;
		goto free_fb;
	}

	priv->cache = (unsigned char *) get_zeroed_page(GFP_KERNEL);
	if (!priv->cache) {
		dev_err(&spi->dev, "Couldn't allocate memory for cache.\n");
		err = -ENOMEM;
		goto free_buffer;
	}

	pcd8544_init(spi, priv);

	defio->delay = HZ / priv->refresh_rate;
	defio->deferred_io = pcd8544_deferred_io;

	fbdev->fbdefio = defio;
	fbdev->fbops = &pcd8544_fb_ops;
	fbdev->screen_base = (char __iomem *) priv->buffer;
	fbdev->screen_size = PCD8544_BUFFER;
	fbdev->fix = pcd8544_fb_fix;
	fbdev->var = pcd8544_fb_var;
	fbdev->pseudo_palette = NULL;
	fbdev->flags = FBINFO_FLAG_DEFAULT;

	fb_deferred_io_init(fbdev);

	err = register_framebuffer(fbdev);
	if (err) {
		dev_err(&spi->dev, "Couldn't register framebuffer.\n");
		goto cleanup_deferred;
	}

	return 0;

cleanup_deferred:
	fb_deferred_io_cleanup(fbdev);
	free_page((unsigned long) priv->cache);
free_buffer:
	free_page((unsigned long) priv->buffer);
free_fb:
	framebuffer_release(fbdev);

	return err;
}

static int pcd8544_remove(struct spi_device *spi)
{
	struct pcd8544_info *priv = spi_get_drvdata(spi);
	struct fb_info *fbdev = container_of((void *) priv, struct fb_info,
		par);

	unregister_framebuffer(fbdev);
	fb_deferred_io_cleanup(fbdev);
	free_page((unsigned long) priv->cache);
	free_page((unsigned long) priv->buffer);
	framebuffer_release(fbdev);

	return 0;
}

static const struct of_device_id pcd8544_dt_ids[] = {
	{.compatible = "philips,pcd8544"},
	{},
};
MODULE_DEVICE_TABLE(of, pcd8544_dt_ids);

static const struct spi_device_id pcd8544_spi_ids[] = {
	{"pcd8544", 0},
	{},
};
MODULE_DEVICE_TABLE(spi, pcd8544_spi_ids);

static struct spi_driver pcd8544_driver = {
	.driver = {
		.name		= "pcd8544",
		.of_match_table	= pcd8544_dt_ids,
	},
	.probe	= pcd8544_probe,
	.remove	= pcd8544_remove,
};

module_spi_driver(pcd8544_driver);

MODULE_AUTHOR("Krzysztof Bak <contact@itachi.pl>");
MODULE_DESCRIPTION("Framebuffer driver for Philips PCD8544 LCD controller.");
MODULE_LICENSE("GPL v2");