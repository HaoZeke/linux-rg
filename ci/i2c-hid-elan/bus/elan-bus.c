// SPDX-License-Identifier: GPL-2.0-only
/*
 * Two PCI functions that act as LPSS I2C controllers, each with one ELAN
 * HID-over-I2C device behind it.
 *
 * QEMU has no such controller. This module binds to any PCI function that
 * driver_override gives it. It builds the device tree of the laptop, a PCI
 * function, a platform device and an I2C adapter, and takes over the power
 * management of drivers/mfd/intel-lpss*.c and i2c-designware-*.c: the same
 * callbacks, driver flags, autosuspend delay and pm_runtime_allow(). The ACPI
 * table of the guest describes the HID devices, so i2c_hid_acpi binds to them.
 *
 * The HID devices answer what the driver asks at probe. They never freeze:
 * this module cannot show the fault of the hardware.
 */
#include <linux/acpi.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/unaligned.h>

#define REG_HID_DESC	0x01
#define REG_REPORT_DESC	0x02
#define REG_INPUT	0x03
#define REG_OUTPUT	0x04
#define REG_COMMAND	0x05
#define REG_DATA	0x06
#define VENDOR_ELAN	0x04f3

/* A mouse with one button and two relative axes. */
static const u8 report_desc[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x09, 0x01, 0xa1, 0x00,
	0x05, 0x09, 0x19, 0x01, 0x29, 0x01, 0x15, 0x00, 0x25, 0x01,
	0x95, 0x01, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x07,
	0x81, 0x03, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81,
	0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xc0, 0xc0,
};

struct elan_bus {
	struct i2c_adapter adapter;
	__le16 hid_desc[15];
};

static void answer(struct elan_bus *bus, u16 reg, struct i2c_msg *msg)
{
	const void *from = NULL;
	size_t len = 0;

	if (reg == REG_HID_DESC) {
		from = bus->hid_desc;
		len = sizeof(bus->hid_desc);
	} else if (reg == REG_REPORT_DESC) {
		from = report_desc;
		len = sizeof(report_desc);
	}
	memset(msg->buf, 0, msg->len);
	if (from)
		memcpy(msg->buf, from, min_t(size_t, len, msg->len));
}

static int elan_bus_xfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int num)
{
	struct elan_bus *bus = i2c_get_adapdata(adapter);
	struct device *dev = adapter->dev.parent;
	u16 reg = 0;
	int i, ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;
	for (i = 0; i < num; i++) {
		if (msgs[i].flags & I2C_M_RD)
			answer(bus, reg, &msgs[i]);
		else if (msgs[i].len >= 2)
			reg = get_unaligned_le16(msgs[i].buf);
	}
	pm_runtime_put_autosuspend(dev);
	return num;
}

static u32 elan_bus_func(struct i2c_adapter *adapter)
{
	return I2C_FUNC_I2C | I2C_FUNC_SMBUS_EMUL;
}

static const struct i2c_algorithm elan_bus_algo = {
	.xfer = elan_bus_xfer,
	.functionality = elan_bus_func,
};

static int elan_i2c_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct elan_bus *bus;
	const u16 desc[15] = {
		30, 0x0100, sizeof(report_desc), REG_REPORT_DESC, REG_INPUT, 5,
		REG_OUTPUT, 0, REG_COMMAND, REG_DATA, VENDOR_ELAN,
		/* The touchpad has its own ID. That of the touchscreen is made up. */
		PCI_FUNC(to_pci_dev(dev->parent)->devfn) ? 0x328e : 0x900c,
		1,
	};
	int i, ret;

	bus = devm_kzalloc(dev, sizeof(*bus), GFP_KERNEL);
	if (!bus)
		return -ENOMEM;
	for (i = 0; i < ARRAY_SIZE(desc); i++)
		bus->hid_desc[i] = cpu_to_le16(desc[i]);
	bus->adapter.owner = THIS_MODULE;
	bus->adapter.algo = &elan_bus_algo;
	bus->adapter.dev.parent = dev;
	strscpy(bus->adapter.name, "ELAN test bus", sizeof(bus->adapter.name));
	ACPI_COMPANION_SET(&bus->adapter.dev, ACPI_COMPANION(dev));
	i2c_set_adapdata(&bus->adapter, bus);
	platform_set_drvdata(pdev, bus);

	dev_pm_set_driver_flags(dev, DPM_FLAG_SMART_PREPARE | DPM_FLAG_SMART_SUSPEND);
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	pm_runtime_get_sync(dev);
	ret = i2c_add_adapter(&bus->adapter);
	pm_runtime_put_autosuspend(dev);
	if (ret)
		pm_runtime_disable(dev);
	return ret;
}

static void elan_i2c_remove(struct platform_device *pdev)
{
	struct elan_bus *bus = platform_get_drvdata(pdev);

	pm_runtime_get_sync(&pdev->dev);
	i2c_del_adapter(&bus->adapter);
	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_put_noidle(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
}

static int elan_i2c_prepare(struct device *dev)
{
	return !has_acpi_companion(dev);
}

static int elan_i2c_suspend(struct device *dev)
{
	struct elan_bus *bus = dev_get_drvdata(dev);

	i2c_mark_adapter_suspended(&bus->adapter);
	return 0;
}

static int elan_i2c_resume(struct device *dev)
{
	struct elan_bus *bus = dev_get_drvdata(dev);

	i2c_mark_adapter_resumed(&bus->adapter);
	return 0;
}

static int elan_bus_nop(struct device *dev)
{
	return 0;
}

static const struct dev_pm_ops elan_i2c_pm = {
	.prepare = elan_i2c_prepare,
	LATE_SYSTEM_SLEEP_PM_OPS(elan_i2c_suspend, elan_i2c_resume)
	RUNTIME_PM_OPS(elan_bus_nop, elan_bus_nop, NULL)
};

static struct platform_driver elan_i2c_driver = {
	.driver = {
		.name = "elan_bus_i2c",
		.pm = &elan_i2c_pm,
	},
	.probe = elan_i2c_probe,
	.remove = elan_i2c_remove,
};

static int elan_pci_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct platform_device_info info = {
		.parent = &pdev->dev,
		.fwnode = dev_fwnode(&pdev->dev),
		.name = "elan_bus_i2c",
		.id = PCI_FUNC(pdev->devfn),
	};
	struct platform_device *child;
	int ret;

	ret = pcim_enable_device(pdev);
	if (ret)
		return ret;
	pdev->d3cold_delay = 0;
	child = platform_device_register_full(&info);
	if (IS_ERR(child))
		return PTR_ERR(child);
	pci_set_drvdata(pdev, child);
	dev_pm_set_driver_flags(&pdev->dev, DPM_FLAG_SMART_SUSPEND);
	pm_runtime_put(&pdev->dev);
	pm_runtime_allow(&pdev->dev);
	return 0;
}

static void elan_pci_remove(struct pci_dev *pdev)
{
	pm_runtime_forbid(&pdev->dev);
	pm_runtime_get_sync(&pdev->dev);
	platform_device_unregister(pci_get_drvdata(pdev));
}

static int resume_child(struct device *dev, void *data)
{
	if (!dev_pm_smart_suspend(dev))
		pm_runtime_resume(dev);
	return 0;
}

static int elan_pci_prepare(struct device *dev)
{
	device_for_each_child_reverse(dev, NULL, resume_child);
	return 0;
}

static const struct dev_pm_ops elan_pci_pm = {
	.prepare = elan_pci_prepare,
	LATE_SYSTEM_SLEEP_PM_OPS(elan_bus_nop, elan_bus_nop)
	RUNTIME_PM_OPS(elan_bus_nop, elan_bus_nop, NULL)
};

/* No IDs: only driver_override binds a function to this driver. */
static const struct pci_device_id elan_pci_ids[] = { { } };

static struct pci_driver elan_pci_driver = {
	.name = "elan_bus",
	.id_table = elan_pci_ids,
	.probe = elan_pci_probe,
	.remove = elan_pci_remove,
	.driver.pm = &elan_pci_pm,
};

static int __init elan_bus_init(void)
{
	int ret = platform_driver_register(&elan_i2c_driver);

	if (ret)
		return ret;
	ret = pci_register_driver(&elan_pci_driver);
	if (ret)
		platform_driver_unregister(&elan_i2c_driver);
	return ret;
}
module_init(elan_bus_init);

static void __exit elan_bus_exit(void)
{
	pci_unregister_driver(&elan_pci_driver);
	platform_driver_unregister(&elan_i2c_driver);
}
module_exit(elan_bus_exit);

MODULE_DESCRIPTION("Two I2C controllers with ELAN HID devices for a guest");
MODULE_LICENSE("GPL");
