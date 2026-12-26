// SPDX-License-Identifier: GPL-2.0-only
/*
 * A USB-C port with a DisplayPort dock, both made of software.
 *
 * The port is a controller for tcpm. The dock answers what tcpm sends: it
 * takes the 5 V contract, reports the DisplayPort mode and enters it. The
 * port and the mux behind it are what tcpm would drive on a real board, so
 * the decisions of tcpm are real and only the wire is not.
 *
 * Files of the device usb-dock:
 *   plugged   1 plugs the dock in, 0 takes it out
 *   hpd       the dock tells whether a monitor is on it (Attention)
 *   mux       how the pins are switched: usb, safe, or mode
 *   sent      the structured commands that tcpm sent since the last plug
 */
#include <linux/bits.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/usb/pd.h>
#include <linux/usb/pd_vdo.h>
#include <linux/usb/tcpm.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>
#include <linux/workqueue.h>

#define DOCK_VID	0x1209
#define DOCK_PID	0x0001
#define DOCK_DP_CAPS	(DP_CAP_UFP_D | DP_CAP_SIGNALLING_HBR3 << 2 | \
			 BIT(DP_PIN_ASSIGN_C) << 8)
#define PORT_DP_CAPS	(DP_CAP_DFP_D | DP_CAP_SIGNALLING_HBR3 << 2 | \
			 DP_CAP_RECEPTACLE | BIT(DP_PIN_ASSIGN_C) << 8)

struct dock {
	struct tcpc_dev tcpc;
	struct tcpm_port *port;
	struct typec_mux_dev *mux;
	struct delayed_work reply_work;
	struct pd_message reply;
	unsigned long mux_mode;
	unsigned int rev;
	unsigned int id;
	bool plugged;
	bool vbus;
	bool hpd;
	unsigned long sent;
};

static struct platform_device *dock_pdev;

static const u32 source_pdos[] = {
	PDO_FIXED(5000, 900, PDO_FIXED_USB_COMM),
};

static const struct property_entry dp_props[] = {
	PROPERTY_ENTRY_U16("svid", USB_TYPEC_DP_SID),
	PROPERTY_ENTRY_U32("vdo", PORT_DP_CAPS),
	{ }
};

static const struct property_entry mux_props[] = {
	PROPERTY_ENTRY_BOOL("mode-switch"),
	{ }
};

static const struct software_node mux_node = {
	.name = "usb-dock-mux",
	.properties = mux_props,
};

static const struct property_entry port_props[] = {
	PROPERTY_ENTRY_STRING("power-role", "source"),
	PROPERTY_ENTRY_STRING("data-role", "host"),
	PROPERTY_ENTRY_U32_ARRAY("source-pdos", source_pdos),
	PROPERTY_ENTRY_REF("mode-switch", &mux_node),
	{ }
};

static const struct software_node port_node = {
	.name = "usb-dock-port",
	.properties = port_props,
};

static const struct software_node altmodes_node = {
	.name = "altmodes",
	.parent = &port_node,
};

static const struct software_node dp_node = {
	.name = "displayport",
	.parent = &altmodes_node,
	.properties = dp_props,
};

static const struct software_node *dock_nodes[] = {
	&mux_node, &port_node, &altmodes_node, &dp_node, NULL
};

static struct dock *to_dock(struct tcpc_dev *tcpc)
{
	return container_of(tcpc, struct dock, tcpc);
}

/* The dock sends one message at a time, a little after the port did. */
static void dock_send(struct dock *dock, u8 type, const u32 *data, int count)
{
	int i;

	memset(&dock->reply, 0, sizeof(dock->reply));
	dock->reply.header = PD_HEADER_LE(type, TYPEC_SINK, TYPEC_DEVICE,
					  dock->rev, dock->id++, count);
	for (i = 0; i < count; i++)
		dock->reply.payload[i] = cpu_to_le32(data[i]);
	schedule_delayed_work(&dock->reply_work, msecs_to_jiffies(3));
}

static void dock_reply_work(struct work_struct *work)
{
	struct dock *dock = container_of(work, struct dock, reply_work.work);

	if (dock->plugged)
		tcpm_pd_receive(dock->port, &dock->reply, TCPC_TX_SOP);
}

static u32 dock_dp_status(struct dock *dock)
{
	return DP_STATUS_CON_UFP_D | DP_STATUS_ENABLED |
	       (dock->hpd ? DP_STATUS_HPD_STATE : 0);
}

static void dock_vdm(struct dock *dock, u32 header)
{
	u32 vdo[5] = { header | VDO_CMDT(CMDT_RSP_ACK) };
	int cmd = PD_VDO_CMD(header);
	int count = 1;

	if (!PD_VDO_SVDM(header) || PD_VDO_CMDT(header) != CMDT_INIT)
		return;

	__set_bit(cmd, &dock->sent);
	switch (cmd) {
	case CMD_DISCOVER_IDENT:
		vdo[1] = VDO_IDH(0, 1, IDH_PTYPE_PERIPH, 1, 0, 2, DOCK_VID);
		vdo[3] = DOCK_PID << 16;
		count = 4;
		break;
	case CMD_DISCOVER_SVID:
		vdo[1] = USB_TYPEC_DP_SID << 16;
		count = 2;
		break;
	case CMD_DISCOVER_MODES:
		vdo[1] = DOCK_DP_CAPS;
		count = 2;
		break;
	case CMD_ENTER_MODE:
	case CMD_EXIT_MODE:
	case DP_CMD_CONFIGURE:
		break;
	case DP_CMD_STATUS_UPDATE:
		vdo[1] = dock_dp_status(dock);
		count = 2;
		break;
	default:
		vdo[0] = header | VDO_CMDT(CMDT_RSP_NAK);
	}
	dock_send(dock, PD_DATA_VENDOR_DEF, vdo, count);
}

static int dock_pd_transmit(struct tcpc_dev *tcpc, enum tcpm_transmit_type type,
			    const struct pd_message *msg, unsigned int rev)
{
	struct dock *dock = to_dock(tcpc);
	u32 request = RDO_FIXED(1, 900, 900, RDO_USB_COMM);
	u16 header;

	/* The cable has no chip that answers. */
	if (type == TCPC_TX_SOP_PRIME) {
		tcpm_pd_transmit_complete(dock->port, TCPC_TX_FAILED);
		return 0;
	}

	tcpm_pd_transmit_complete(dock->port, TCPC_TX_SUCCESS);
	if (type != TCPC_TX_SOP || !msg)
		return 0;

	header = le16_to_cpu(msg->header);
	dock->rev = rev;
	if (pd_header_cnt(header)) {
		if (pd_header_type(header) == PD_DATA_SOURCE_CAP)
			dock_send(dock, PD_DATA_REQUEST, &request, 1);
		else if (pd_header_type(header) == PD_DATA_VENDOR_DEF)
			dock_vdm(dock, le32_to_cpu(msg->payload[0]));
		return 0;
	}

	switch (pd_header_type(header)) {
	case PD_CTRL_SOFT_RESET:
		dock->id = 0;
		dock_send(dock, PD_CTRL_ACCEPT, NULL, 0);
		break;
	case PD_CTRL_GET_SINK_CAP:
	case PD_CTRL_GET_SOURCE_CAP:
		dock_send(dock, PD_CTRL_NOT_SUPP, NULL, 0);
		break;
	}
	return 0;
}

static int dock_init(struct tcpc_dev *tcpc)
{
	return 0;
}

static int dock_get_vbus(struct tcpc_dev *tcpc)
{
	return to_dock(tcpc)->vbus;
}

static int dock_set_vbus(struct tcpc_dev *tcpc, bool on, bool charge)
{
	struct dock *dock = to_dock(tcpc);

	if (dock->vbus != on) {
		dock->vbus = on;
		tcpm_vbus_change(dock->port);
	}
	return 0;
}

static int dock_set_cc(struct tcpc_dev *tcpc, enum typec_cc_status cc)
{
	return 0;
}

static int dock_get_cc(struct tcpc_dev *tcpc, enum typec_cc_status *cc1,
		       enum typec_cc_status *cc2)
{
	*cc1 = to_dock(tcpc)->plugged ? TYPEC_CC_RD : TYPEC_CC_OPEN;
	*cc2 = TYPEC_CC_OPEN;
	return 0;
}

static int dock_set_polarity(struct tcpc_dev *tcpc,
			     enum typec_cc_polarity polarity)
{
	return 0;
}

static int dock_set_on(struct tcpc_dev *tcpc, bool on)
{
	return 0;
}

static int dock_set_roles(struct tcpc_dev *tcpc, bool attached,
			  enum typec_role role, enum typec_data_role data)
{
	return 0;
}

static int dock_mux_set(struct typec_mux_dev *mux,
			struct typec_mux_state *state)
{
	struct dock *dock = typec_mux_get_drvdata(mux);

	dock->mux_mode = state->mode;
	return 0;
}

static ssize_t plugged_store(struct device *dev, struct device_attribute *attr,
			     const char *buf, size_t size)
{
	struct dock *dock = dev_get_drvdata(dev);
	bool plugged;
	int ret;

	ret = kstrtobool(buf, &plugged);
	if (ret)
		return ret;

	if (plugged) {
		dock->id = 0;
		dock->hpd = false;
		dock->sent = 0;
	}
	dock->plugged = plugged;
	tcpm_cc_change(dock->port);
	return size;
}
static DEVICE_ATTR_WO(plugged);

static ssize_t hpd_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t size)
{
	struct dock *dock = dev_get_drvdata(dev);
	u32 vdo[2];
	int ret;

	ret = kstrtobool(buf, &dock->hpd);
	if (ret)
		return ret;

	vdo[0] = VDO(USB_TYPEC_DP_SID, 1, SVDM_VER_2_0, CMD_ATTENTION) |
		 VDO_OPOS(USB_TYPEC_DP_MODE);
	vdo[1] = dock_dp_status(dock);
	dock_send(dock, PD_DATA_VENDOR_DEF, vdo, 2);
	return size;
}
static DEVICE_ATTR_WO(hpd);

static ssize_t mux_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct dock *dock = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n",
			  dock->mux_mode == TYPEC_STATE_SAFE ? "safe" :
			  dock->mux_mode == TYPEC_STATE_USB ? "usb" : "mode");
}
static DEVICE_ATTR_RO(mux);

static ssize_t sent_show(struct device *dev, struct device_attribute *attr,
			 char *buf)
{
	static const struct {
		int cmd;
		const char *name;
	} names[] = {
		{ CMD_DISCOVER_IDENT, "identity" },
		{ CMD_DISCOVER_SVID, "svids" },
		{ CMD_DISCOVER_MODES, "modes" },
		{ CMD_ENTER_MODE, "enter" },
		{ CMD_EXIT_MODE, "exit" },
	};
	struct dock *dock = dev_get_drvdata(dev);
	int i, len = 0;

	for (i = 0; i < ARRAY_SIZE(names); i++)
		if (test_bit(names[i].cmd, &dock->sent))
			len += sysfs_emit_at(buf, len, "%s%s", len ? "," : "",
					     names[i].name);
	return len + sysfs_emit_at(buf, len, "%s\n", len ? "" : "none");
}
static DEVICE_ATTR_RO(sent);

static struct attribute *dock_attrs[] = {
	&dev_attr_plugged.attr,
	&dev_attr_hpd.attr,
	&dev_attr_mux.attr,
	&dev_attr_sent.attr,
	NULL
};
ATTRIBUTE_GROUPS(dock);

static int dock_probe(struct platform_device *pdev)
{
	struct typec_mux_desc mux_desc = {
		.fwnode = software_node_fwnode(&mux_node),
		.set = dock_mux_set,
	};
	struct dock *dock;

	dock = devm_kzalloc(&pdev->dev, sizeof(*dock), GFP_KERNEL);
	if (!dock)
		return -ENOMEM;

	platform_set_drvdata(pdev, dock);
	INIT_DELAYED_WORK(&dock->reply_work, dock_reply_work);
	dock->mux_mode = TYPEC_STATE_USB;
	mux_desc.drvdata = dock;
	dock->mux = typec_mux_register(&pdev->dev, &mux_desc);
	if (IS_ERR(dock->mux))
		return PTR_ERR(dock->mux);

	dock->tcpc.fwnode = software_node_fwnode(&port_node);
	dock->tcpc.init = dock_init;
	dock->tcpc.get_vbus = dock_get_vbus;
	dock->tcpc.set_vbus = dock_set_vbus;
	dock->tcpc.set_cc = dock_set_cc;
	dock->tcpc.get_cc = dock_get_cc;
	dock->tcpc.set_polarity = dock_set_polarity;
	dock->tcpc.set_vconn = dock_set_on;
	dock->tcpc.set_pd_rx = dock_set_on;
	dock->tcpc.set_roles = dock_set_roles;
	dock->tcpc.pd_transmit = dock_pd_transmit;
	dock->port = tcpm_register_port(&pdev->dev, &dock->tcpc);
	if (IS_ERR(dock->port)) {
		typec_mux_unregister(dock->mux);
		return PTR_ERR(dock->port);
	}
	return 0;
}

static void dock_remove(struct platform_device *pdev)
{
	struct dock *dock = platform_get_drvdata(pdev);

	dock->plugged = false;
	cancel_delayed_work_sync(&dock->reply_work);
	tcpm_unregister_port(dock->port);
	typec_mux_unregister(dock->mux);
}

static struct platform_driver dock_driver = {
	.driver = {
		.name = "usb-dock",
		.dev_groups = dock_groups,
	},
	.probe = dock_probe,
	.remove = dock_remove,
};

static int __init dock_module_init(void)
{
	int ret;

	ret = software_node_register_node_group(dock_nodes);
	if (ret)
		return ret;

	ret = platform_driver_register(&dock_driver);
	if (ret)
		goto err_nodes;

	dock_pdev = platform_device_register_simple("usb-dock",
						    PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(dock_pdev)) {
		ret = PTR_ERR(dock_pdev);
		goto err_driver;
	}
	return 0;

err_driver:
	platform_driver_unregister(&dock_driver);
err_nodes:
	software_node_unregister_node_group(dock_nodes);
	return ret;
}
module_init(dock_module_init);

static void __exit dock_module_exit(void)
{
	platform_device_unregister(dock_pdev);
	platform_driver_unregister(&dock_driver);
	software_node_unregister_node_group(dock_nodes);
}
module_exit(dock_module_exit);

MODULE_DESCRIPTION("A USB-C port with a DisplayPort dock for a test of tcpm");
MODULE_LICENSE("GPL");
