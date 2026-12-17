/*
 * A sys driver for accton as1813_64o System EEPROM
 *
 * Copyright (C) 2026 Accton Technology Corporation.
 * rayx_huang <rayx_huang@edge-core.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 */

#include <linux/module.h>
#include <linux/init.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/stat.h>
#include <linux/sysfs.h>
#include <linux/hwmon-sysfs.h>
#include <linux/ipmi.h>
#include <linux/ipmi_smi.h>
#include <linux/platform_device.h>
#include "accton_ipmi_intf.h"
#include <linux/mutex.h>

#define DRVNAME "as1813_64o_sys"

#define IPMI_READ_MAX_LEN 128

#define EEPROM_NAME "eeprom"
#define EEPROM_SIZE 256

#define IPMI_SYSEEPROM_READ_CMD 0x18
#define IPMI_CPLD_VERSION_CMD   0x20

enum cpld_version_id {
    CPU_CPLD_VERSION,
    FPGA_VERSION,
    FAN_CPLD_VERSION,
    DCSCM_CPLD_VERSION,
    SYS_CPLD_VERSION,
    CPLD1_VERSION,
    CPLD2_VERSION,
    NUM_CPLD_VERSIONS,
};

static const unsigned char cpld_addr[] = {
    [CPU_CPLD_VERSION]   = 0x21,
    [FPGA_VERSION]       = 0x60,
    [FAN_CPLD_VERSION]   = 0x33,
    [DCSCM_CPLD_VERSION] = 0x06,
    [SYS_CPLD_VERSION]   = 0x61,
    [CPLD1_VERSION]      = 0x64,
    [CPLD2_VERSION]      = 0x65,
};

static int as1813_64o_sys_probe(struct platform_device *pdev);
static void as1813_64o_sys_remove(struct platform_device *pdev);

struct as1813_64o_sys_data {
	struct platform_device *pdev;
	struct mutex update_lock;
	struct ipmi_data ipmi;
	unsigned char ipmi_resp_eeprom[EEPROM_SIZE];
	unsigned char ipmi_tx_data[2];
	struct bin_attribute eeprom;
};

static struct as1813_64o_sys_data *data = NULL;

static struct platform_driver as1813_64o_sys_driver = {
	.probe = as1813_64o_sys_probe,
	.remove = as1813_64o_sys_remove,
	.driver = {
		.name = DRVNAME,
		.owner = THIS_MODULE,
	},
};

/* EEPROM read via IPMI OEM command 0x18 */
static ssize_t show_version(struct device *dev, struct device_attribute *da,
			    char *buf)
{
	struct sensor_device_attribute *attr = to_sensor_dev_attr(da);
	unsigned char resp[2] = {0};
	unsigned char tx_data;
	int status;

	mutex_lock(&data->update_lock);
	tx_data = cpld_addr[attr->index];
	status = ipmi_send_message(&data->ipmi, IPMI_CPLD_VERSION_CMD,
				   &tx_data, 1, resp, sizeof(resp));
	if (status != 0 || data->ipmi.rx_result != 0)
		status = -EIO;
	mutex_unlock(&data->update_lock);

	if (status)
		return status;

	return sprintf(buf, "%x.%x\n", resp[0], resp[1]);
}

static SENSOR_DEVICE_ATTR(cpu_cpld_version, S_IRUGO, show_version, NULL, CPU_CPLD_VERSION);
static SENSOR_DEVICE_ATTR(fpga_version, S_IRUGO, show_version, NULL, FPGA_VERSION);
static SENSOR_DEVICE_ATTR(fan_cpld_version, S_IRUGO, show_version, NULL, FAN_CPLD_VERSION);
static SENSOR_DEVICE_ATTR(dcscm_cpld_version, S_IRUGO, show_version, NULL, DCSCM_CPLD_VERSION);
static SENSOR_DEVICE_ATTR(sys_cpld_version, S_IRUGO, show_version, NULL, SYS_CPLD_VERSION);
static SENSOR_DEVICE_ATTR(cpld1_version, S_IRUGO, show_version, NULL, CPLD1_VERSION);
static SENSOR_DEVICE_ATTR(cpld2_version, S_IRUGO, show_version, NULL, CPLD2_VERSION);

static struct attribute *as1813_64o_sys_attrs[] = {
	&sensor_dev_attr_cpu_cpld_version.dev_attr.attr,
	&sensor_dev_attr_fpga_version.dev_attr.attr,
	&sensor_dev_attr_fan_cpld_version.dev_attr.attr,
	&sensor_dev_attr_dcscm_cpld_version.dev_attr.attr,
	&sensor_dev_attr_sys_cpld_version.dev_attr.attr,
	&sensor_dev_attr_cpld1_version.dev_attr.attr,
	&sensor_dev_attr_cpld2_version.dev_attr.attr,
	NULL,
};

static const struct attribute_group as1813_64o_sys_group = {
	.attrs = as1813_64o_sys_attrs,
};

/* EEPROM read via IPMI OEM command 0x18 */
static ssize_t sys_eeprom_read(loff_t off, char *buf, size_t count)
{
	int status = 0;
	unsigned char length;

	if ((off + count) > EEPROM_SIZE)
		return -EINVAL;

	length = (count >= IPMI_READ_MAX_LEN) ? IPMI_READ_MAX_LEN : count;
	data->ipmi_tx_data[0] = (off & 0xff);
	data->ipmi_tx_data[1] = length;
	status = ipmi_send_message(&data->ipmi, IPMI_SYSEEPROM_READ_CMD,
				   data->ipmi_tx_data, sizeof(data->ipmi_tx_data),
				   data->ipmi_resp_eeprom + off, length);
	if (unlikely(status != 0))
		return status;

	if (unlikely(data->ipmi.rx_result != 0))
		return -EIO;

	memcpy(buf, data->ipmi_resp_eeprom + off, length);
	return length;
}

static ssize_t sysfs_bin_read(struct file *filp, struct kobject *kobj,
			      struct bin_attribute *attr,
			      char *buf, loff_t off, size_t count)
{
	ssize_t retval = 0;

	if (unlikely(!count))
		return count;

	mutex_lock(&data->update_lock);

	while (count) {
		ssize_t status;

		status = sys_eeprom_read(off, buf, count);
		if (status <= 0) {
			if (retval == 0)
				retval = status;
			break;
		}

		buf += status;
		off += status;
		count -= status;
		retval += status;
	}

	mutex_unlock(&data->update_lock);
	return retval;
}

static int sysfs_eeprom_init(struct kobject *kobj, struct bin_attribute *eeprom)
{
	sysfs_bin_attr_init(eeprom);
	eeprom->attr.name = EEPROM_NAME;
	eeprom->attr.mode = S_IRUGO;
	eeprom->read = sysfs_bin_read;
	eeprom->size = EEPROM_SIZE;
	eeprom->write = NULL;

	return sysfs_create_bin_file(kobj, eeprom);
}

static void sysfs_eeprom_cleanup(struct kobject *kobj,
				 struct bin_attribute *eeprom)
{
	sysfs_remove_bin_file(kobj, eeprom);
}

static int as1813_64o_sys_probe(struct platform_device *pdev)
{
	int status;

	status = sysfs_create_group(&pdev->dev.kobj, &as1813_64o_sys_group);
	if (status)
		return status;

	status = sysfs_eeprom_init(&pdev->dev.kobj, &data->eeprom);
	if (status) {
		sysfs_remove_group(&pdev->dev.kobj, &as1813_64o_sys_group);
		return status;
	}

	dev_info(&pdev->dev, "device created\n");
	return 0;
}

static void as1813_64o_sys_remove(struct platform_device *pdev)
{
	sysfs_eeprom_cleanup(&pdev->dev.kobj, &data->eeprom);
	sysfs_remove_group(&pdev->dev.kobj, &as1813_64o_sys_group);
}

static int __init as1813_64o_sys_init(void)
{
	int ret;

	data = kzalloc(sizeof(struct as1813_64o_sys_data), GFP_KERNEL);
	if (!data) {
		ret = -ENOMEM;
		goto alloc_err;
	}

	mutex_init(&data->update_lock);

	/*
	 * Register the device before the driver, so that no sysfs attribute
	 * exists until the IPMI user is ready; tear down in reverse order.
	 */
	data->pdev = platform_device_register_simple(DRVNAME, -1, NULL, 0);
	if (IS_ERR(data->pdev)) {
		ret = PTR_ERR(data->pdev);
		goto dev_reg_err;
	}

	ret = init_ipmi_data(&data->ipmi, 0, &data->pdev->dev);
	if (ret)
		goto ipmi_err;

	ret = platform_driver_register(&as1813_64o_sys_driver);
	if (ret < 0)
		goto dri_reg_err;

	return 0;

dri_reg_err:
	ipmi_destroy_user(data->ipmi.user);
ipmi_err:
	platform_device_unregister(data->pdev);
dev_reg_err:
	kfree(data);
alloc_err:
	return ret;
}

static void __exit as1813_64o_sys_exit(void)
{
	platform_driver_unregister(&as1813_64o_sys_driver);
	ipmi_destroy_user(data->ipmi.user);
	platform_device_unregister(data->pdev);
	kfree(data);
}

MODULE_AUTHOR("rayx_huang <rayx_huang@edge-core.com>");
MODULE_DESCRIPTION("as1813_64o_sys driver");
MODULE_LICENSE("GPL");

module_init(as1813_64o_sys_init);
module_exit(as1813_64o_sys_exit);
