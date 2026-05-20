#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/of.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/timer.h>
#include <linux/jiffies.h>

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

#define LCD_COLS 16
#define LCD_ROWS 2 
#define MAX_USER_INPUT 500

static const int LCD_PAGE_SIZE = LCD_ROWS*LCD_COLS;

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

    pr_info("LCD_DRIVER: backlight turning on\n");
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

    pr_info("LCD_DRIVER: backlight turning off\n");
    if (lcd_client) {
        ret = i2c_master_send(lcd_client, &data, 1);
        if (ret < 0)
            pr_err("LCD_DRIVER: Failed to send I2C command (err: %d)\n", ret);
    }
}

static void lcd_send_nibble(unsigned char nibble, unsigned char mode)
{
    unsigned char pin_state = nibble | mode | backlight; 
    unsigned char pulse_high = pin_state | LCD_PIN_EN;
    unsigned char pulse_low = pin_state & ~LCD_PIN_EN;

	int ret;

	if (!lcd_client) return;

	ret = i2c_master_send(lcd_client, &pulse_high, 1);
	if (ret < 0){
		pr_err("LCD_DRIVER: Failed to send I2C command\n");
	}
    udelay(1);
    
    
	ret = i2c_master_send(lcd_client, &pulse_low, 1);
	if (ret < 0){
		pr_err("LCD_DRIVER: Failed to send I2C command\n");
	}
    usleep_range(50, 100);
}

static void lcd_send_byte(unsigned char val, unsigned char mode) {
    lcd_send_nibble(val & 0xF0, mode);
    lcd_send_nibble((val << 4) & 0xF0, mode);
}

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

static void lcd_clear(void)
{	
	if (!lcd_client) return;
    pr_info("LCD_DRIVER: Clearing display\n");
    lcd_send_byte(LCD_CMD_CLEAR, LCD_MODE_CMD);
    usleep_range(2000, 3000);
}

static void lcd_write_line(char *data, size_t row) {
    size_t i;
    unsigned char row_address;

    if (!lcd_client || !data) return;
    if (row >= LCD_ROWS) return;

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

    for (i = 0; i < LCD_COLS; i++) {
        if (data[i] == '\0') break;
        lcd_send_byte(data[i], LCD_MODE_DATA);
    }
}

static void lcd_page_write(char *data, int size)
{
	int i = 0;
	char buf[LCD_COLS +1];

	if (!lcd_client || !data) return;

	while(i < LCD_ROWS && size > 0){
		memcpy(buf, data + i*LCD_COLS, LCD_COLS);
		buf[LCD_COLS] = '\0';
		lcd_write_line(buf, i);
		pr_info("debug:%s\n", buf);
		size -= LCD_COLS;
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
    lcd_page_write(data_buffer + (current_page * LCD_PAGE_SIZE), LCD_PAGE_SIZE);

    if (blink_interval > 0) {
        schedule_delayed_work(dwork, msecs_to_jiffies(blink_interval * 1000));
    }

    mutex_unlock(&state_mutex);
}

static void set_interval(int val)
{
    if (val == 0) {
        cancel_delayed_work_sync(&lcd_work);
        blink_interval = 0;
        pr_info("LCD_DRIVER: Resetting page changing interval\n");
        return;
    }
    
    blink_interval = val;
    pr_info("LCD_DRIVER: Setting interval to %d seconds\n", blink_interval);

    cancel_delayed_work_sync(&lcd_work);
    schedule_delayed_work(&lcd_work, msecs_to_jiffies(blink_interval * 1000));
}

static void lcd_write(char *data, int size)
{
	if (size <= 0 || size >= MAX_USER_INPUT-1) return;

	cancel_delayed_work_sync(&lcd_work);

	memset(data_buffer,0,sizeof(data_buffer));
	memcpy(data_buffer, data, size);

	data_buffer[size] = '\0';

	lcd_clear();
	current_page = 0;

	if (size <= LCD_PAGE_SIZE){
		lcd_page_write(data, size);
		pages = 1;
	} else {
		pages = ((size + (LCD_PAGE_SIZE - 1))/ LCD_PAGE_SIZE);
		lcd_page_write(data, size);
		if (blink_interval > 0) {
        schedule_delayed_work(&lcd_work, msecs_to_jiffies(blink_interval * 1000));
    	}
	}
}

static ssize_t write(struct file *file, const char __user *buf, size_t count,
		     loff_t *ppos)
{
	char kbuf[MAX_USER_INPUT];
	int val;
	ssize_t retval = count;

	pr_info("LCD_DRIVER: Write called\n");

	if (count == 0) return 0;

	if (count >= sizeof(kbuf)) return -EINVAL;

	if (copy_from_user(kbuf, buf, count)) return -EFAULT;
	kbuf[count] = '\0';

	if (count > 0 && kbuf[count - 1] == '\n')
		kbuf[count - 1] = '\0';

	if (mutex_lock_interruptible(&state_mutex)) return -ERESTARTSYS;
		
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
        if (kstrtoint(kbuf + 10, 11, &val) < 0 || val < 0 || val >= pages) {
			pr_err("LCD_DRIVER: Invalid page value\n");
			retval = -EINVAL;
			goto unlock;
		}
		lcd_clear();
		lcd_page_write(data_buffer + val*LCD_PAGE_SIZE, LCD_PAGE_SIZE);
		current_page = val;
	} else {
		retval = -EINVAL;
	}

unlock:
	mutex_unlock(&state_mutex);
	return retval;
}

static const struct file_operations fops = { .owner = THIS_MODULE,
					     .write = write };

static int probe(struct i2c_client *client, const struct i2c_device_id *id)
{
	struct device *dev = &client->dev;
	struct device *dev_ret;
	int status = 0;

	pr_info("LCD_DRIVER: Probe called\n");

#ifdef STATIC_DEVNR
	dev_nr = STATIC_DEVNR;
	status = register_chrdev_region(dev_nr, MINORMASK + 1, "lcd");
#else
	status = alloc_chrdev_region(&dev_nr, 0, 1, "lcd");
#endif
	if (status) {
		pr_err("LCD_DRIVER - Error reserving the region of device numbers\n");
		return status;
	}

	cdev_init(&my_cdev, &fops);
	my_cdev.owner = THIS_MODULE;

	status = cdev_add(&my_cdev, dev_nr, 1);
	if (status) {
		pr_err("LCD_DRIVER - Error adding cdev\n");
		goto free_devnr;
	}

	my_class = class_create(THIS_MODULE, "lcd_class");
	if (IS_ERR(my_class)) {
		pr_err("LCD_DRIVER - Could not create class my_class\n");
		status = -ENOMEM;
		goto delete_cdev;
	}

	dev_ret = device_create(my_class, dev, dev_nr, NULL, "lcd");
	if (IS_ERR(dev_ret)) {
		pr_err("LCD_DRIVER - Could not create device node\n");
		status = PTR_ERR(dev_ret);
		goto delete_class;
	}

	lcd_client = client;

	dev_info(dev, "Driver loaded successfully (Major %d)\n",
		 MAJOR(dev_nr));
	
	lcd_init();
	lcd_backlight_on();
	//lcd_write_line("hello jaj", 0);
	//lcd_write_line("       rold", 1);

	INIT_DELAYED_WORK(&lcd_work, lcd_work_handler);

	return 0;

delete_class:
	class_destroy(my_class);
delete_cdev:
	cdev_del(&my_cdev);
free_devnr:
	unregister_chrdev_region(dev_nr, 1);
	return status;
}

static int remove(struct i2c_client *client)
{
	pr_info("LCD_DRIVER: Remove called\n");
	lcd_backlight_off();
	cancel_delayed_work_sync(&lcd_work);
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