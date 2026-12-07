// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2017-2026 KUNBUS GmbH

#include <linux/firmware.h>
#include <linux/math.h>
#include "fwuFlashFileMain.h"
#include "piFirmwareUpdate.h"
#include "piIOComm.h"
#include "RS485FwuCommand.h"
#include "revpi_core.h"

#define TFPGA_HEAD_DATA_OFFSET			6
#define	CHUNK_TRANSMISSION_ATTEMPTS		10
#define	FLASH_ERASE_ATTEMPTS			5
#define	FLASH_UPLOAD_ATTEMPTS			3

// ret < 0: error
// ret == 0: no update needed
// ret > 0: updated
/*
 * Legacy gateways answer on their side address (left 1, right 2), which is
 * also the bootloader address of IO modules. Only trust gateways found in
 * the RS485 scan.
 */
static bool gateway_blocks_fwu_addr(unsigned int dev_addr)
{
	bool left = (dev_addr == 1);
	bool scanned = false;
	SDevice *dev;
	u16 type;
	int i;

	for (i = 0; i < RevPiDevice_getDevCnt(); i++) {
		dev = RevPiDevice_getDev(i);
		type = dev->sId.i16uModulType & PICONTROL_NOT_CONNECTED_MASK;
		if (!module_is_gateway(type))
			continue;
		if ((dev->i8uAddress < PICONTROL_DEV_FIRST_RIGHT) != left)
			continue;
		if (!dev->i8uScan)
			return true;
		scanned = true;
	}

	/* gateway not in the configuration */
	if (test_bit(left ? PICONTROL_DEV_FLAG_GATE_LEFT :
		     PICONTROL_DEV_FLAG_GATE_RIGHT, &piDev_g.flags))
		return !scanned;

	return false;
}

static bool legacy_gateway_blocks(u8 addr, u16 module_type)
{
	unsigned int dev_addr = RevPiDevice_getFwuAddress(addr);

	if (module_is_gateway(module_type) || !gateway_blocks_fwu_addr(dev_addr))
		return false;

	pr_err("firmware update of module %u not possible while the %s gateway runs legacy firmware, update or remove the gateway first\n",
	       addr, dev_addr == 1 ? "left" : "right");
	return true;
}

int FWU_update(tpiControlInst *priv, SDevice *pDev_p)
{
	struct file *input;
	char *filename;
	char *data = NULL;
	loff_t length;
	int ret = -EINVAL;
	TFileHead header;
	T_KUNBUS_APPL_DESCR *pApplDesc;
	int read;

	if (pDev_p->sId.i16uModulType & PICONTROL_NOT_CONNECTED) {
		printUserMsg(priv, "Disconnected modules can't be updated");
		return -EOPNOTSUPP;
	}

	if (pDev_p->sId.i16uModulType >= PICONTROL_SW_OFFSET) {
		printUserMsg(priv, "Virtual modules don't have firmware to update");
		return -EOPNOTSUPP;
	}

	if (pDev_p->i8uAddress == 0) {
		printUserMsg(priv, "RevPi has no firmware to update");
		return -EOPNOTSUPP;
	}

	if (legacy_gateway_blocks(pDev_p->i8uAddress,
				  pDev_p->sId.i16uModulType))
		return -EBUSY;

	filename = kmalloc(PATH_MAX, GFP_KERNEL);
	if (!filename)
		return -ENOMEM;

	sprintf(filename, FIRMWARE_PATH "/fw_%05d_%03d.fwu", pDev_p->sId.i16uModulType, pDev_p->sId.i16uHW_Revision);

	input = open_filename(filename, O_RDONLY);

	if (!input) {
		kfree(filename);
		return -ENOENT;
	}

	read = kernel_read(input, (char *)&header, sizeof(header), &input->f_pos);
	if (read < (int) sizeof(header)) {
		pr_err("kernel_read returned %d: %s, %lld\n", read, filename, input->f_pos);
		ret = -EINVAL;
		goto laError;
	}

	if (header.dat.usType != pDev_p->sId.i16uModulType) {
		if (header.dat.usType == KUNBUS_FW_DESCR_TYP_PI_DIO_14
		    && (pDev_p->sId.i16uModulType == KUNBUS_FW_DESCR_TYP_PI_DO_16
			|| pDev_p->sId.i16uModulType == KUNBUS_FW_DESCR_TYP_PI_DI_16))
		{
			// this exception is allowed
			// DIO, DI and DO use the same software
		}
		else
		{
			pr_err("Module type does not match: %d != %d\nFirmware file %s is corrupt!\n", header.dat.usType, pDev_p->sId.i16uModulType, filename);
			ret = -ENODEV;
			goto laError;
		}
	}
	if (header.dat.usHwRev != pDev_p->sId.i16uHW_Revision) {
		pr_err("HW revision does not match: %d != %d\nFirmware file %s is corrupt!\n", header.dat.usHwRev, pDev_p->sId.i16uHW_Revision, filename);
		ret = -ENODEV;
		goto laError;
	}

	length = vfs_llseek(input, 0, SEEK_END);
	pr_info("firmware file length: %ld\n", (long int)length);

	length -= header.ulLength + 6; // without header
	if (length < (loff_t) sizeof(T_KUNBUS_APPL_DESCR)) {
		pr_err("firmware file %s is too short\n", filename);
		ret = -EINVAL;
		goto laError;
	}
	data = kmalloc(length, GFP_KERNEL);
	if (data == NULL) {
		pr_err("out of memory\n");
		goto laError;
	}

	// seek to the begin of the application descriptor, if we are not already there
	vfs_llseek(input, header.ulLength + 6, SEEK_SET);

	// read the whole file
	read = kernel_read(input, data, length, &input->f_pos);
	if (read < length) {
		pr_err("kernel_read returned %d: %s, %lld\n", read, filename, input->f_pos);
		goto laError;
	}

	pApplDesc = (T_KUNBUS_APPL_DESCR *)data;

	if ((pApplDesc->i8uSwMajor < pDev_p->sId.i16uSW_Major)
	    || (pApplDesc->i8uSwMajor == pDev_p->sId.i16uSW_Major && pApplDesc->i16uSwMinor <= pDev_p->sId.i16uSW_Minor)) {
		// firmware file is older or equal than firmware in module -> nothing to do
		printUserMsg(priv, "firmware is up to date: %d.%d >= %d.%d",
			pDev_p->sId.i16uSW_Major, pDev_p->sId.i16uSW_Minor,
			pApplDesc->i8uSwMajor, pApplDesc->i16uSwMinor);
		ret = 0;
		goto laError;
	}

	printUserMsg(priv, "update firmware: %d.%d --> %d.%d",
		pDev_p->sId.i16uSW_Major, pDev_p->sId.i16uSW_Minor,
		pApplDesc->i8uSwMajor, pApplDesc->i16uSwMinor);

	if (PiBridgeMaster_FWUModeEnter(pDev_p->i8uAddress, pDev_p->i8uScan) == 0) {
		msleep(500);

		ret = PiBridgeMaster_FWUflashErase();
		if (ret) {
			goto laError;
		}

		ret = PiBridgeMaster_FWUflashWrite(header.dat.ulFlashStart, data, length);
		if (ret) {
			goto laError;
		}

		PiBridgeMaster_FWUReset();
		printUserMsg(priv, "firmware update successful");
		ret = 1;	// success
	}

laError:
	kfree(data);
	kfree(filename);
	close_filename(input);
	if (ret < 0)
		printUserMsg(priv, "firmware update failed");
	return ret;
}

static bool firmware_is_newer(unsigned int major_a, unsigned int minor_a,
			      unsigned int major_b, unsigned int minor_b)
{
	if (major_a < major_b)
		return false;
	if (major_a > major_b)
		return true;
	if (minor_a > minor_b)
		return true;
	return false;
}

static int flash_chunk(unsigned int dev_addr, unsigned int chunk_addr,
		       unsigned char *chunk_data, unsigned int chunk_len,
		       unsigned int *retrans)

{
	unsigned int attempts = CHUNK_TRANSMISSION_ATTEMPTS;
	int ret;

	do {
		ret = fwuWrite(dev_addr, chunk_addr, chunk_data, chunk_len);
		if (ret) {
			/*
			 * A failure may result from a protocol communication
			 * error. Retry to submit the chunk a if attempts are
			 * left.
			 */
			usleep_range(1000, 2000);
			attempts--;
			pr_debug("Error transmitting firmware for flash addr 0x%08x, len %u: %i (left attempts: %u)\n",
				chunk_addr, chunk_len, ret, attempts);
		}
	} while (ret && attempts);

	*retrans = CHUNK_TRANSMISSION_ATTEMPTS - attempts;

	return ret;
}

int flash_firmware(unsigned int dev_addr, unsigned int flash_addr,
		   unsigned char *upload_data, unsigned int upload_len)
{
	unsigned int upload_offset = 0;
	unsigned int total_retrans = 0;
	unsigned int chunk_len;
	unsigned int retrans;
	int ret = 0;

	while (upload_len) {
		/*
		 * The bootloader answers right after programming, so a
		 * chunk of a few bytes is answered before a slow master
		 * has released the bus. Split the last two chunks evenly.
		 * Even length only, the bootloader needs half word aligned
		 * flash addresses.
		 */
		if (upload_len <= MAX_FWU_DATA_SIZE)
			chunk_len = upload_len;
		else if (upload_len < 2 * MAX_FWU_DATA_SIZE)
			chunk_len = round_up(upload_len / 2, 2);
		else
			chunk_len = MAX_FWU_DATA_SIZE;

		ret = flash_chunk(dev_addr, flash_addr + upload_offset,
				  upload_data + upload_offset, chunk_len,
				  &retrans);
		total_retrans += retrans;
		if (ret)
			break;

		upload_offset += chunk_len;
		upload_len -= chunk_len;
	}

	if (total_retrans)
		pr_warn("%u retransmissions during firmware update required\n",
			total_retrans);

	return ret;
}

/* the bootloader does not listen while it erases */
static void wait_for_bootloader(unsigned int dev_addr)
{
	unsigned long timeout = jiffies + msecs_to_jiffies(FWU_ERASE_TIMEOUT);

	while (time_before(jiffies, timeout)) {
		if (fwuDetectUpdateModeDevice(dev_addr) >= 0)
			return;
		msleep(100);
	}
}

int erase_flash(unsigned int dev_addr)
{
	unsigned int attempts = FLASH_ERASE_ATTEMPTS;
	int ret;

	do {
		unsigned long start = jiffies;

		ret = fwuEraseFlash(dev_addr);
		if (ret) {
			attempts--;
			pr_warn("flash erase failed after %u ms: %d (attempts left: %u)\n",
				jiffies_to_msecs(jiffies - start), ret,
				attempts);
			if (attempts)
				wait_for_bootloader(dev_addr);
		}
	} while (ret && attempts);

	/* failure */
	if (ret)
		return ret;

	if (attempts != FLASH_ERASE_ATTEMPTS)
		pr_warn("flash erase needed %u retries\n",
			FLASH_ERASE_ATTEMPTS - attempts);
	return 0;
}

/* quirk for old gateways: recover from being stuck in the bootloader */
void quirk_recover_stuck_gateways(void)
{
	bool gateway = false;
	int module_type;
	u8 addr;
	int i;

	for (i = 0; i < RevPiDevice_getDevCnt() && !gateway; i++) {
		module_type = RevPiDevice_getDev(i)->sId.i16uModulType &
			      PICONTROL_NOT_CONNECTED_MASK;
		gateway = module_is_gateway(module_type);
	}

	if (!gateway)
		return;

	for (addr = 1; addr <= 2; addr++) {
		module_type = fwuDetectUpdateModeDevice(addr);
		if (module_type < 0 || !module_is_gateway(module_type))
			continue;

		pr_info("recovering gateway stuck in bootloader (address %u)\n",
			addr);
		fwuResetModule(addr);
	}
}

int upload_firmware(SDevice *sdev, const struct firmware *fw, u32 mask,
		    unsigned int module_type, unsigned int hw_rev)
{
	T_KUNBUS_APPL_DESCR *desc;
	unsigned int flash_offset;
	unsigned int upload_len;
	unsigned int enter_addr;
	unsigned int dev_addr;
	unsigned int attempt;
	bool force_upload;
	bool old_gateway;
	TFileHead *hdr;
	bool update;

	force_upload  = !!(mask & PICONTROL_FIRMWARE_FORCE_UPLOAD);
	/*
	 * Gateways with firmware from before the ModGateCom protocol do
	 * not take part in the module scan.
	 */
	old_gateway = !sdev->i8uScan && module_is_gateway(module_type);

	hdr = (TFileHead *) &fw->data[0];
	if (fw->size < sizeof(*hdr)) {
		pr_err("firmware corrupted: size %zu smaller than header\n",
			fw->size);
		return -EIO;
	}
	if (hdr->dat.usType != module_type) {
		if (hdr->dat.usType != KUNBUS_FW_DESCR_TYP_PI_DIO_14)
			return -EIO;
		if ((module_type != KUNBUS_FW_DESCR_TYP_PI_DO_16) &&
		    (module_type != KUNBUS_FW_DESCR_TYP_PI_DI_16))
			return -EIO;
	}

	if (hdr->dat.usHwRev != hw_rev) {
		pr_err("HW revision %u in FW does not match HW revision %u of device\n",
			hdr->dat.usHwRev, hw_rev);
		return -EIO;
	}
	/* Flashing starts with an offset to the "fpga" element of the
	   TFileHead structure */
	flash_offset = hdr->ulLength + TFPGA_HEAD_DATA_OFFSET;

	if (fw->size <= flash_offset ||
	    fw->size - flash_offset < sizeof(*desc)) {
		pr_err("firmware corrupted: invalid header length %u in firmware with size %zu\n",
			hdr->ulLength, fw->size);
		return -EIO;
	}
	desc = (T_KUNBUS_APPL_DESCR *) &fw->data[flash_offset];
	update = firmware_is_newer(desc->i8uSwMajor,
				   desc->i16uSwMinor,
				   sdev->sId.i16uSW_Major,
				   sdev->sId.i16uSW_Minor);
	if (update) {
		pr_info("Updating firmware from %u.%u to %u.%u\n",
			sdev->sId.i16uSW_Major, sdev->sId.i16uSW_Minor,
			desc->i8uSwMajor, desc->i16uSwMinor);
	} else if (force_upload) {
		pr_info("Forced replacement of firmware %u.%u to %u.%u\n",
			sdev->sId.i16uSW_Major, sdev->sId.i16uSW_Minor,
			desc->i8uSwMajor, desc->i16uSwMinor);
	} else {
		pr_info("Firmware %u.%u already up to date. Use forced upload to override with firmware %u.%u\n",
			sdev->sId.i16uSW_Major, sdev->sId.i16uSW_Minor,
			desc->i8uSwMajor, desc->i16uSwMinor);
		return 1;
	}

	upload_len = fw->size - flash_offset;

	/*
	 * Old mGates always use 2 as device address, in application and
	 * bootloader mode. They ignore their configured address.
	 */
	enter_addr = old_gateway ? 2 : sdev->i8uAddress;

	if (legacy_gateway_blocks(sdev->i8uAddress, module_type))
		return -EBUSY;

	if (!(mask & PICONTROL_FIRMWARE_RESCUE_MODE)) {
		if (fwuEnterFwuMode(enter_addr) < 0) {
			pr_err("error entering firmware update mode\n");
			return -EIO;
		}
	}

	if (old_gateway)
		dev_addr = 2;
	else
		dev_addr = RevPiDevice_getFwuAddress(sdev->i8uAddress);

	pr_info("using bootloader address %u for module %u\n", dev_addr,
		sdev->i8uAddress);

	msleep(500);

	for (attempt = 1; attempt <= FLASH_UPLOAD_ATTEMPTS; attempt++) {
		if (attempt > 1) {
			pr_warn("retrying firmware upload (attempt %u of %u)\n",
				attempt, FLASH_UPLOAD_ATTEMPTS);

			/*
			 * A module which missed the unconfirmed broadcast
			 * stays in the IO protocol and disturbs the upload.
			 * Try again to move it to gate protocol.
			 */
			piIoComm_gotoGateProtocol();

			/* let the other parsers discard the incomplete frame */
			msleep(50);

			/*
			 * The module itself may have missed the broadcast
			 * and with it the update mode request. Repeat it,
			 * a module already in the bootloader ignores it.
			 */
			if (!(mask & PICONTROL_FIRMWARE_RESCUE_MODE)) {
				fwuEnterFwuMode(enter_addr);
				msleep(500);
			}
		}

		/*
		 * Only erase when a bootloader answers on the address. The
		 * reported module type is deliberately not compared, some
		 * bootloaders announce a wrong type.
		 */
		if (fwuDetectUpdateModeDevice(dev_addr) < 0) {
			pr_err("no device in update mode on address %u\n",
			       dev_addr);
			continue;
		}

		if (erase_flash(dev_addr)) {
			pr_err("failed to erase flash\n");
			continue;
		}
		if (flash_firmware(dev_addr, hdr->dat.ulFlashStart,
				   (unsigned char *) desc, upload_len)) {
			pr_err("Errors while flashing firmware\n");
			continue;
		}
		break;
	}

	/*
	 * Do not reset the module when the upload failed. Old bootloaders
	 * start a half written application, which crashes and leaves the
	 * module unreachable until it is reflashed over SWD. In update
	 * mode the module stays recoverable with another update attempt.
	 */
	if (attempt > FLASH_UPLOAD_ATTEMPTS) {
		pr_err("firmware upload failed, module stays in update mode, run the update again\n");
		return -EIO;
	}

	pr_info("Firmware upload successful.");

	/* a driven sniff pin traps old modules in the ROM bootloader */
	piIoComm_releaseSniffPins();
	if (fwuResetModule(dev_addr) < 0) {
		pr_err("failed to reset after firmware update\n");
		return -EIO;
	}

	return 0;
}
