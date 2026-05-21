#define LCD_DEBUG 0

#if LCD_DEBUG
    #define lcd_info(fmt, ...) pr_info("LCD_DRIVER: " fmt, ##__VA_ARGS__)
#else
    #define lcd_info(fmt, ...) no_printk(fmt, ##__VA_ARGS__)
#endif

#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/of.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/string.h>

#define LCD_BACKLIGHT_ON  0x08   //Backlight on
#define LCD_BACKLIGHT_OFF 0x00   //Backlight off

#define LCD_ROW1_ADDR 0x80 		 //Cursor at line 1
#define LCD_ROW2_ADDR 0xC0 		 //Cursor at line 2
#define LCD_ROW3_ADDR 0x94 		 //Cursor at line 3
#define LCD_ROW4_ADDR 0xD4 		 //Cursor at line 4

#define LCD_PIN_RS          0x01 // Register Select (0 = Command, 1 = Data)
#define LCD_PIN_RW          0x02 // Read/Write (0 = Write, 1 = Read)
#define LCD_PIN_EN          0x04 // Enable pulse pin

#define LCD_MODE_CMD        0x00 // Command mode (RS = 0)
#define LCD_MODE_DATA       0x01 // Data mode (RS = 1)

#define LCD_CMD_CLEAR       0x01 // Clear display
#define LCD_CMD_RETURN_HOME 0x02 // Return cursor home
#define LCD_CMD_ENTRY_MODE  0x06 // Entry mode: Increment cursor, no display shift
#define LCD_CMD_DISPLAY_ON  0x0C // Display control: Display ON, Cursor OFF, Blink OFF
#define LCD_CMD_4BIT_MODE   0x20 // Set 4-bit mode
#define LCD_CMD_FUNC_SET    0x28 // Function set: 4-bit mode, 2 lines, 5x8 font
#define LCD_CMD_WAKEUP      0x30 // Initialization wake-up command

#define MAX_USER_INPUT 500

#define MAX_LCD_COLS 20
#define MAX_LCD_ROWS 4

static int lcd_cols = 20;
static int lcd_rows = 4;
static int lcd_page_size = 80;
static struct device *lcd_device_node;

static unsigned char backlight;
static int blink_interval = 1;
static struct delayed_work lcd_work;

static char data_buffer[MAX_USER_INPUT+1];
static int pages = 0;
static int current_page = 0;

static dev_t dev_nr;
static struct cdev my_cdev;
static struct class *my_class = NULL;
static struct i2c_client *lcd_client;

static DEFINE_MUTEX(state_mutex);

static void lcd_backlight_on(void){
	char data = LCD_BACKLIGHT_ON;
    int ret;
	backlight = LCD_BACKLIGHT_ON;

    lcd_info("backlight turning on\n");
    if (lcd_client) {
        ret = i2c_master_send(lcd_client, &data, 1);
        if (ret < 0)
            pr_err("LCD_DRIVER: Failed to send I2C command (err: %d)\n", ret);
    }
}

static void lcd_backlight_off(void){
	char data = LCD_BACKLIGHT_OFF;
    int ret;
	backlight = LCD_BACKLIGHT_OFF;

    lcd_info("backlight turning off\n");
    if (lcd_client) {
        ret = i2c_master_send(lcd_client, &data, 1);
        if (ret < 0)
            pr_err("LCD_DRIVER: Failed to send I2C command (err: %d)\n", ret);
    }
}

/*
 Sends 4bit data packet to lcd
*/
static void lcd_send_nibble(unsigned char nibble, unsigned char mode)
{
    unsigned char pin_state = nibble | mode | backlight; 
    unsigned char pulse_high = pin_state | LCD_PIN_EN;
    unsigned char pulse_low = pin_state & ~LCD_PIN_EN;

	int ret;

	if (!lcd_client) return;

	ret = i2c_master_send(lcd_client, &pulse_high, 1);
	if (ret < 0){
		pr_err_ratelimited("LCD_DRIVER: Failed to send I2C command\n");
	}
    udelay(1);
    
	ret = i2c_master_send(lcd_client, &pulse_low, 1);
	if (ret < 0){
		pr_err_ratelimited("LCD_DRIVER: Failed to send I2C command\n");
	}
    usleep_range(50, 100);
}

/*
 Sends single character to lcd
*/
static void lcd_send_byte(unsigned char val, unsigned char mode) {
    lcd_send_nibble(val & 0xF0, mode);
    lcd_send_nibble((val << 4) & 0xF0, mode);
}

/*
 Default I2C lcd display initialization
*/
static void lcd_init(void){
    lcd_send_nibble(LCD_CMD_WAKEUP, LCD_MODE_CMD);
    usleep_range(5000, 6000);
    lcd_send_nibble(LCD_CMD_WAKEUP, LCD_MODE_CMD);
    usleep_range(200, 300);
    lcd_send_nibble(LCD_CMD_WAKEUP, LCD_MODE_CMD);
    lcd_send_nibble(LCD_CMD_4BIT_MODE, LCD_MODE_CMD);

    lcd_send_byte(LCD_CMD_FUNC_SET, LCD_MODE_CMD);
    lcd_send_byte(LCD_CMD_DISPLAY_ON, LCD_MODE_CMD);
    lcd_send_byte(LCD_CMD_ENTRY_MODE, LCD_MODE_CMD);
    lcd_send_byte(LCD_CMD_CLEAR, LCD_MODE_CMD);
    usleep_range(2000, 3000);
}

/*
 Clears lcd screen
*/
static void lcd_clear(void)
{	
	if (!lcd_client) return;
    lcd_info("Clearing display\n");
    lcd_send_byte(LCD_CMD_CLEAR, LCD_MODE_CMD);
    usleep_range(2000, 3000);
}

/*
 Prints provided data to a single lcd row
*/
static void lcd_write_line(char *data, size_t row) {
    size_t i;
    unsigned char row_address;

    if (!lcd_client || !data) return;
    if (row >= lcd_rows) return;

    switch (row) {
        case 0:
            row_address = LCD_ROW1_ADDR;
            break;
        case 1:
            row_address = LCD_ROW2_ADDR;
            break;
        case 2:
            row_address = LCD_ROW3_ADDR;
            break;
        case 3:
            row_address = LCD_ROW4_ADDR;
            break;
        default:
            return; 
    }

    lcd_send_byte(row_address, LCD_MODE_CMD);

    for (i = 0; i < lcd_cols; i++) {
        if (data[i] == '\0') break;
        lcd_send_byte(data[i], LCD_MODE_DATA);
    }
}

/*
 Fills whole screen page with provided data
*/
static void lcd_page_write(char *data, int size)
{
	int i = 0;
	int copy_size = 0;
	char buf[MAX_LCD_COLS +1];

	if (!lcd_client || !data) return;

	while(i < lcd_rows && size > 0){
		copy_size = (size < lcd_cols) ? size : lcd_cols;
        memcpy(buf, data + i * lcd_cols, copy_size);
		buf[copy_size] = '\0';
		lcd_write_line(buf, i);
		size -= copy_size;
		i++;
	}
}

static void lcd_work_handler(struct work_struct *work)
{
    struct delayed_work *dwork = to_delayed_work(work);

    mutex_lock(&state_mutex);

    if (current_page >= pages-1) {
        current_page = 0;
    }else{
		current_page++;
	}

	lcd_clear();
    lcd_page_write(data_buffer + (current_page * lcd_page_size), lcd_page_size);

	if (blink_interval > 0 && pages > 1) {
        schedule_delayed_work(dwork, msecs_to_jiffies(blink_interval * 1000));
    }

    mutex_unlock(&state_mutex);
}

static void set_interval(int val)
{
    if (val == 0) {
        blink_interval = 0;
        lcd_info("Resetting page changing interval\n");
        return;
    }
    
    blink_interval = val;
    lcd_info("Setting interval to %d seconds\n", blink_interval);
}

/*	
 Writes provided data string
 into lcd's screen. If provided data
 is to large for set screen size,
 whole string is split into pages
 and put on global lcd data buffer
*/	
static void lcd_write(char *data, int size)
{
	if (size <= 0 || size >= MAX_USER_INPUT-1) return;

	memset(data_buffer,0,sizeof(data_buffer));
	memcpy(data_buffer, data, size);

	data_buffer[size] = '\0';

	lcd_clear();
	current_page = 0;

	if (size <= lcd_page_size){
		lcd_page_write(data, size);
		pages = 1;
	} else {
		pages = ((size + (lcd_page_size - 1))/ lcd_page_size);
		lcd_page_write(data, size);
	}
}

static ssize_t lcd_cols_show(struct device *dev, struct device_attribute *attr, char *buf) {
    return sysfs_emit(buf, "%d\n", lcd_cols);
}

static ssize_t lcd_cols_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count) {
    int val;

    if (kstrtoint(buf, 10, &val) < 0 || val <= 0 || val > MAX_LCD_COLS) return -EINVAL;

	cancel_delayed_work_sync(&lcd_work);
    mutex_lock(&state_mutex);
    lcd_cols = val;
    lcd_page_size = lcd_cols * lcd_rows;
    
    lcd_clear();
    //memset(data_buffer, 0, sizeof(data_buffer));
    //pages = 0;
	pages = ((strlen(data_buffer) + (lcd_page_size - 1))/ lcd_page_size);
    current_page = 0;
    mutex_unlock(&state_mutex);

	if (blink_interval > 0 && pages > 1) {
    schedule_delayed_work(&lcd_work, msecs_to_jiffies(blink_interval * 1000));
    }

    lcd_info("Columns set to %d\n", lcd_cols);
    return count;
}
static DEVICE_ATTR_RW(lcd_cols);

static ssize_t lcd_rows_show(struct device *dev, struct device_attribute *attr, char *buf) {
    return sysfs_emit(buf, "%d\n", lcd_rows);
}

static ssize_t lcd_rows_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count) {
    int val;

    if (kstrtoint(buf, 10, &val) < 0 || val <= 0 || val > MAX_LCD_ROWS) return -EINVAL;

	cancel_delayed_work_sync(&lcd_work);
    mutex_lock(&state_mutex);
    lcd_rows = val;
    lcd_page_size = lcd_cols * lcd_rows;
    
    lcd_clear();
    //memset(data_buffer, 0, sizeof(data_buffer));
    //pages = 0;
	pages = ((strlen(data_buffer) + (lcd_page_size - 1))/ lcd_page_size);
    current_page = 0;
    mutex_unlock(&state_mutex);

	if (blink_interval > 0 && pages > 1) {
    schedule_delayed_work(&lcd_work, msecs_to_jiffies(blink_interval * 1000));
    }

    lcd_info("Rows set to %d\n", lcd_rows);
    return count;
}
static DEVICE_ATTR_RW(lcd_rows);

static ssize_t write(struct file *file, const char __user *buf, size_t count,
		     loff_t *ppos)
{
	char *kbuf;
    int val;
    ssize_t retval = count;

	lcd_info("Write called\n");

	if (count == 0) return 0;

	if (count >= MAX_USER_INPUT) return -EINVAL;

	kbuf = memdup_user_nul(buf, count);
    if (IS_ERR(kbuf)) return PTR_ERR(kbuf);

	if (count > 0 && kbuf[count - 1] == '\n')
		kbuf[count - 1] = '\0';
	
	cancel_delayed_work_sync(&lcd_work);

	mutex_lock(&state_mutex);
		
	if (strncmp(kbuf, "data:", 5) == 0) {
        char *message = kbuf + 5;
        int msg_len = strlen(message);
        if (msg_len == 0) {
			cancel_delayed_work_sync(&lcd_work);
			lcd_clear();
			memset(data_buffer,0,sizeof(data_buffer));
			pages = 0;
			current_page = 0;
        }
		lcd_write(message, msg_len);

	} else if (strncmp(kbuf, "interval:", 9) == 0) {
        if (kstrtoint(kbuf + 9, 10, &val) < 0 || val < 0) {
			pr_err("LCD_DRIVER: Invalid interval value\n");
			retval = -EINVAL;
			goto unlock;
		}
		set_interval(val);

	} else if (strncmp(kbuf, "backlight_on", 12) == 0) {
		lcd_backlight_on();
	} else if (strncmp(kbuf, "backlight_off", 13) == 0) {
		lcd_backlight_off();
	} else if (strncmp(kbuf, "clear", 5) == 0) {
		lcd_clear();
	} else if (strncmp(kbuf, "show_page:", 10) == 0) {
        if (kstrtoint(kbuf + 10, 10, &val) < 0 || val < 0 || val >= pages) {
			pr_err("LCD_DRIVER: Invalid page value\n");
			retval = -EINVAL;
			goto unlock;
		}
		lcd_clear();
		lcd_page_write(data_buffer + val*lcd_page_size, lcd_page_size);
		current_page = val;
	} else {
		retval = -EINVAL;
	}

unlock:
	mutex_unlock(&state_mutex);
	if (blink_interval > 0 && pages > 1) {
    schedule_delayed_work(&lcd_work, msecs_to_jiffies(blink_interval * 1000));
    }
    kfree(kbuf);
    return retval;
}

static const struct file_operations fops = { .owner = THIS_MODULE,
					     .write = write };

static int probe(struct i2c_client *client, const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	int status = 0;

	lcd_info("Probe called\n");

	status = alloc_chrdev_region(&dev_nr, 0, 1, "lcd");
	if (status) {
		pr_err("LCD_DRIVER - Error reserving the region of device numbers\n");
		return status;
	}

	cdev_init(&my_cdev, &fops);
	my_cdev.owner = THIS_MODULE;

	lcd_client = client;

	status = cdev_add(&my_cdev, dev_nr, 1);
	if (status) {
		pr_err("LCD_DRIVER - Error adding cdev\n");
		goto free_devnr;
	}

	my_class = class_create(THIS_MODULE, "lcd");
	if (IS_ERR(my_class)) {
		pr_err("LCD_DRIVER - Could not create class my_class\n");
		status = -ENOMEM;
		goto delete_cdev;
	}

	lcd_device_node = device_create(my_class, dev, dev_nr, NULL, "lcd");
    if (IS_ERR(lcd_device_node)) {
        pr_err("LCD_DRIVER - Could not create device node\n");
        status = PTR_ERR(lcd_device_node);
        goto delete_class;
    }

    if (device_create_file(lcd_device_node, &dev_attr_lcd_cols) ||
        device_create_file(lcd_device_node, &dev_attr_lcd_rows)) {
        pr_err("LCD_DRIVER - Failed to create sysfs attributes\n");
        status = -EFAULT;
        goto delete_sysfs_files;
    }

	dev_info(dev, "Driver loaded successfully (Major %d)\n",
		 MAJOR(dev_nr));
	
	lcd_init();
	lcd_backlight_on();

	INIT_DELAYED_WORK(&lcd_work, lcd_work_handler);

	return 0;
delete_sysfs_files:
	device_remove_file(lcd_device_node, &dev_attr_lcd_cols);
    device_remove_file(lcd_device_node, &dev_attr_lcd_rows);
	device_destroy(my_class, dev_nr);
delete_class:
	class_destroy(my_class);
delete_cdev:
	cdev_del(&my_cdev);
free_devnr:
	lcd_client = NULL;
	unregister_chrdev_region(dev_nr, 1);
	return status;
}

static int remove(struct i2c_client *client)
{
	lcd_info("Remove called\n");
	cancel_delayed_work_sync(&lcd_work);
	lcd_clear();

	device_remove_file(lcd_device_node, &dev_attr_lcd_cols);
    device_remove_file(lcd_device_node, &dev_attr_lcd_rows);

	device_destroy(my_class, dev_nr);
	class_destroy(my_class);
	cdev_del(&my_cdev);
	unregister_chrdev_region(dev_nr, 1);

	return 0;
}

static const struct of_device_id lcd_matches[] = {
	{
		.compatible = "juliusINC,lcd_driver",
	},
	{},
};

MODULE_DEVICE_TABLE(of, lcd_matches);

static const struct i2c_device_id lcd_id[] = { { "lcd_driver", 0 }, {} };

MODULE_DEVICE_TABLE(i2c, lcd_id);

static struct i2c_driver lcd_i2c_driver = {
    .driver = {
        .name = "lcd_driver",
        .of_match_table = lcd_matches,
    },
    .probe = probe,
    .remove = remove,
    .id_table = lcd_id,
};

module_i2c_driver(lcd_i2c_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Julius");
MODULE_DESCRIPTION("my custom lcd driver");