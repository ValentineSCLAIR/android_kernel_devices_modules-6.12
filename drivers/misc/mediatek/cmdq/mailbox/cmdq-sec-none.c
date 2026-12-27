// SPDX-License-Identifier: GPL-2.0
/*
 * Stand-in for the secure GCE mailbox when there is no secure world driver.
 *
 * Devices such as the MT6789 vcu list a channel of this mailbox next to their
 * normal ones and do not probe before it exists, although only protected video
 * uses it. Provide the channels, and refuse every job sent to them.
 */
#include <linux/mailbox_controller.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define CMDQ_SEC_NONE_CHANS 32

static int cmdq_sec_none_send(struct mbox_chan *chan, void *data)
{
	dev_err_ratelimited(chan->mbox->dev, "secure jobs are not supported\n");
	return -EOPNOTSUPP;
}

static const struct mbox_chan_ops cmdq_sec_none_ops = {
	.send_data = cmdq_sec_none_send,
};

static struct mbox_chan *cmdq_sec_none_xlate(struct mbox_controller *mbox,
					     const struct of_phandle_args *sp)
{
	if (sp->args_count < 1 || sp->args[0] >= mbox->num_chans)
		return ERR_PTR(-EINVAL);

	return &mbox->chans[sp->args[0]];
}

static int cmdq_sec_none_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mbox_controller *mbox;
	int ret;

	mbox = devm_kzalloc(dev, sizeof(*mbox), GFP_KERNEL);
	if (!mbox)
		return -ENOMEM;

	mbox->chans = devm_kcalloc(dev, CMDQ_SEC_NONE_CHANS, sizeof(*mbox->chans), GFP_KERNEL);
	if (!mbox->chans)
		return -ENOMEM;

	mbox->dev = dev;
	mbox->ops = &cmdq_sec_none_ops;
	mbox->num_chans = CMDQ_SEC_NONE_CHANS;
	mbox->of_xlate = cmdq_sec_none_xlate;

	ret = devm_mbox_controller_register(dev, mbox);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register the mailbox\n");

	dev_info(dev, "secure GCE mailbox without secure jobs\n");
	return 0;
}

static const struct of_device_id cmdq_sec_none_of_match[] = {
	{ .compatible = "mediatek,mailbox-gce-sec" },
	{ }
};
MODULE_DEVICE_TABLE(of, cmdq_sec_none_of_match);

static struct platform_driver cmdq_sec_none_driver = {
	.probe = cmdq_sec_none_probe,
	.driver = {
		.name = "cmdq-sec-none",
		.of_match_table = cmdq_sec_none_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(cmdq_sec_none_driver);

MODULE_DESCRIPTION("Secure GCE mailbox without a secure world");
MODULE_LICENSE("GPL");
