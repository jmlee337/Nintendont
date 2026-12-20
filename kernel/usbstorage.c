/*-------------------------------------------------------------

usbstorage.c -- Bulk-only USB mass storage support

Copyright (C) 2008
Sven Peter (svpe) <svpe@gmx.net>
Copyright (C) 2009-2010
tueidj, rodries, Tantric

This software is provided 'as-is', without any express or implied
warranty.  In no event will the authors be held liable for any
damages arising from the use of this software.

Permission is granted to anyone to use this software for any
purpose, including commercial applications, and to alter it and
redistribute it freely, subject to the following restrictions:

1.	The origin of this software must not be misrepresented; you
must not claim that you wrote the original software. If you use
this software in a product, an acknowledgment in the product
documentation would be appreciated but is not required.

2.	Altered source versions must be plainly marked as such, and
must not be misrepresented as being the original software.

3.	This notice may not be removed or altered from any source
distribution.

-------------------------------------------------------------*/
/* Stripped down nintendont port by FIX94 */
#include "Config.h"
#include "debug.h"
#include "usbstorage.h"
#include "usb.h"

#define	TAG_START					0x0BADC0DE

#define	CBW_SIZE					31
#define	CBW_SIGNATURE				0x43425355
#define	CBW_IN						(1 << 7)
#define	CBW_OUT						0

#define	CSW_SIZE					13
#define	CSW_SIGNATURE				0x53425355

#define	SCSI_TEST_UNIT_READY		0x00
#define	SCSI_REQUEST_SENSE			0x03
#define	SCSI_INQUIRY				0x12
#define SCSI_MODE_SENSE_6			0x1A
#define SCSI_START_STOP				0x1B
#define	SCSI_READ_CAPACITY			0x25
#define	SCSI_READ_10				0x28
#define	SCSI_WRITE_10				0x2A

#define	SCSI_SENSE_REPLY_SIZE		18

#define	USB_CLASS_MASS_STORAGE		0x08
#define	MASS_STORAGE_BULK_ONLY		0x50

#define USBSTORAGE_GET_MAX_LUN		0xFE
#define USBSTORAGE_RESET			0xFF

#define	USB_ENDPOINT_BULK			0x02

#define MAX_TRANSFER_SIZE_V5		(16*1024)

#define GETDEVPARAMS_DESC_OFFSET	20
#define GETDEVPARAMS_OUT_SIZE		0xC0

#define SENSE_KEY_NO_SENSE			0x0
#define SENSE_KEY_RECOVERED_ERROR	0x1
#define SENSE_KEY_NOT_READY			0x2
#define SENSE_KEY_MEDIUM_ERROR		0x3
#define SENSE_KEY_ILLEGAL_REQUEST	0x5
#define SENSE_KEY_UNIT_ATTENTION	0x6
#define SENSE_KEY_ABORTED_COMMAND	0xB
#define SENSE_KEY_COMPLETED			0xF

#define SCSI_SENSE_RET_SUCCEEDED 0
#define SCSI_SENSE_RET_RETRY 1
#define	SCSI_SENSE_RET_RESET 2
#define SCSI_SENSE_RET_FAILURE 3

#define SCSI_CMD_RET_SUCCESS 0
#define SCSI_CMD_RET_RETRY 1
#define SCSI_CMD_RET_FAILURE 2

#define TIMEOUT_MS 5000
#define TUN_POLL_TIME_MS 2000

typedef struct _usbendpointdesc
{
	u8 bLength;
	u8 bDescriptorType;
	u8 bEndpointAddress;
	u8 bmAttributes;
	u16 wMaxPacketSize;
	u8 bInterval;
} __attribute__((packed)) usb_endpointdesc;

typedef struct _usbinterfacedesc
{
	u8 bLength;
	u8 bDescriptorType;
	u8 bInterfaceNumber;
	u8 bAlternateSetting;
	u8 bNumEndpoints;
	u8 bInterfaceClass;
	u8 bInterfaceSubClass;
	u8 bInterfaceProtocol;
	u8 iInterface;
	u8 *extra;
	u16 extra_size;
	struct _usbendpointdesc *endpoints;
} __attribute__((packed)) usb_interfacedesc;

typedef struct _usbconfdesc
{
	u8 bLength;
	u8 bDescriptorType;
	u16 wTotalLength;
	u8 bNumInterfaces;
	u8 bConfigurationValue;
	u8 iConfiguration;
	u8 bmAttributes;
	u8 bMaxPower;
	struct _usbinterfacedesc *interfaces;
} __attribute__((packed)) usb_configurationdesc;

typedef struct _usbdevdesc
{
	u8  bLength;
	u8  bDescriptorType;
	u16 bcdUSB;
	u8  bDeviceClass;
	u8  bDeviceSubClass;
	u8  bDeviceProtocol;
	u8  bMaxPacketSize0;
	u16 idVendor;
	u16 idProduct;
	u16 bcdDevice;
	u8  iManufacturer;
	u8  iProduct;
	u8  iSerialNumber;
	u8  bNumConfigurations;
	struct _usbconfdesc *configurations;
} __attribute__((packed)) usb_devdesc;

typedef struct
{
	u32 sector_size;
	u32 sector_count;

	u32 lun;
	u32 vid;
	u32 pid;
	u32 tag;
	u32 interface;
	s32 usb_fd;

	u8 ep_in;
	u8 ep_out;
} important_storage_data;

extern u32 usb_s_size, usb_s_cnt;

static bool __inited = false;
static bool __mounted = false;
static important_storage_data __mounted_device;

static u8 *cbw_buffer = NULL;
static u8 *transferbuffer = NULL;

static s32 ven_fd = -1;
static usb_device_entry AttachedDevices[32] ALIGNED(32);

static struct ipcmessage *venchangemsg = NULL;
static u32 venchange_thread = 0;
static u8 *venchangeheap = NULL;
static s32 venchangequeue = -1;
extern char __ven_change_stack_addr, __ven_change_stack_size;

static bool __ioctl_running = false;
static bool __main_thread_dirty = false;
static bool __slippi_thread_dirty = false;

static u32 __tun_timer_set = false;
static u32 __tun_timer = 0;

static void __set_tun_timer()
{
	__tun_timer = read32(HW_TIMER);
	__tun_timer_set = true;
}

static void __usbstorage_reset(important_storage_data *dev);

static s32 __send_cbw(important_storage_data *dev, u8 lun, u32 len, u8 flags, const u8 *cb, u8 cbLen)
{
	s32 retval = USBSTORAGE_OK;

	if(cbLen == 0 || cbLen > 16)
		return IPC_EINVAL;

	memset(cbw_buffer, 0, CBW_SIZE);

	write32(((u32)cbw_buffer),bswap32(CBW_SIGNATURE));
	write32(((u32)cbw_buffer)+4,bswap32(++dev->tag));
	write32(((u32)cbw_buffer)+8,bswap32(len));
	cbw_buffer[12] = flags;
	cbw_buffer[13] = lun;
	cbw_buffer[14] = (cbLen > 6 ? 10 : 6);

	memcpy(cbw_buffer + 15, cb, cbLen);

	retval = USB_WriteBlkMsg(dev->usb_fd, dev->ep_out, CBW_SIZE, (void *)cbw_buffer);

	if(retval == CBW_SIZE) return USBSTORAGE_OK;
	else if(retval > 0) return USBSTORAGE_ESHORTWRITE;

	return retval;
}

static s32 __read_csw(important_storage_data *dev, u8 *status, u32 *dataResidue, s32 *actualLength)
{
	s32 retval = USBSTORAGE_OK;
	u32 signature, tag, _dataResidue, _status;

	retval = USB_WriteBlkMsg(dev->usb_fd, dev->ep_in, CSW_SIZE, cbw_buffer);
	if (retval < 0)
		return retval;

	if (actualLength != NULL)
		*actualLength = retval;
	if(retval != CSW_SIZE)
		return USBSTORAGE_ESHORTREAD;

	signature = bswap32(read32(((u32)cbw_buffer)));
	tag = bswap32(read32(((u32)cbw_buffer)+4));
	_dataResidue = bswap32(read32(((u32)cbw_buffer)+8));
	_status = cbw_buffer[12];

	if(signature != CSW_SIGNATURE) return USBSTORAGE_ESIGNATURE;

	if(dataResidue != NULL)
		*dataResidue = _dataResidue;
	if(status != NULL)
		*status = _status;

	if(tag != dev->tag) return USBSTORAGE_ETAG;

	return USBSTORAGE_OK;
}

// if returns false, follow with __usbstorage_reset
static bool __cycle(important_storage_data *dev, u8 lun, u8 *buffer, u32 len, u8 *cb, u8 cbLen, u8 write, u8 *_status, u32 *_dataResidue)
{
	s32 retval = USBSTORAGE_OK;

	u8 status=0;
	u32 dataResidue = 0;
	s32 cswActualLength = 0;
	u32 max_size = MAX_TRANSFER_SIZE_V5;
	u8 ep = write ? dev->ep_out : dev->ep_in;

	u8 *_buffer = buffer;
	u32 _len = len;

	retval = __send_cbw(dev, lun, len, (write ? CBW_OUT:CBW_IN), cb, cbLen);
	if (retval < 0)
	{
		dbgprintf("__cycle CBW error: %d\n", retval);
		goto out;
	}

	// linux kernel inserts a delay here for a very small handful of devices
	// (US_FL_GO_SLOW) in my opinion it's not worth tracking their list
	while(_len > 0 && retval >= 0)
	{
		u32 thisLen = _len > max_size ? max_size : _len;
		if ((u32)_buffer&0x1F || !((u32)_buffer&0x10000000))
		{
			if(write) memcpy(transferbuffer, _buffer, thisLen);
			retval = USB_WriteBlkMsg(dev->usb_fd, ep, thisLen, transferbuffer);
			if (!write && retval > 0) memcpy(_buffer, transferbuffer, retval);
		}
		else
			retval = USB_WriteBlkMsg(dev->usb_fd, ep, thisLen, _buffer);

		if (retval == thisLen)
		{
			_len -= retval;
			_buffer += retval;
		}
		else if (retval >= 0)
			break;
	}
	if (retval < 0)
	{
		dbgprintf("__cycle Data error: %d\n", retval);
		// retval < 0 *might* mean STALL so let's try clear halt
		if (USB_ClearHalt(dev->usb_fd, ep) < 0)
		{
			dbgprintf("__cycle clear halt error: %d after Data error\n", retval);
			goto out;
		}
	}

	retval = __read_csw(dev, &status, &dataResidue, &cswActualLength);

	// Some broken devices add unnecessary zero-length packets to the end of
	// their data transfers.  Such packets show up as 0-length CSWs. If we
	// encounter such a thing, try to read the CSW again.
	// linux drivers/usb/storage/transport.c usb_stor_Bulk_transport
	if (retval == USBSTORAGE_ESHORTREAD && cswActualLength == 0)
	{
		dbgprintf("__cycle retrying CSW short read\n");
		retval = __read_csw(dev, &status, &dataResidue, NULL);
	}
	
	if (retval < 0)
	{
		dbgprintf("__cycle CSW error: %d\n", retval);
		// again, retval < 0 *might* mean STALL so let's try clear halt
		if (USB_ClearHalt(dev->usb_fd, dev->ep_in) < 0)
		{
			dbgprintf("__cycle clear halt error: %d after CSW error\n", retval);
			goto out;
		}

		retval = __read_csw(dev, &status, &dataResidue, NULL);
		if (retval < 0)
			dbgprintf("__cycle 2nd CSW error: %d\n", retval);
	}

	if(_status != NULL)
		*_status = status;
	if(_dataResidue != NULL)
		*_dataResidue = dataResidue;

out:
	__set_tun_timer();
	return retval >= 0;
}

bool __has_existing_device_after_change(u32 num_attached_devices)
{
	int i;
	for (i = 0; i < num_attached_devices; i++)
		if (AttachedDevices[i].device_id == __mounted_device.usb_fd)
			return true;
	
	return false;
}

// spec https://www.usb.org/sites/default/files/usbmassbulk_10.pdf
// linux drivers/usb/storage/transport.c usb_stor_reset_common
static void __usbstorage_reset(important_storage_data *dev)
{
	u8 bmRequestType = USB_CTRLTYPE_DIR_HOST2DEVICE | USB_CTRLTYPE_TYPE_CLASS | USB_CTRLTYPE_REC_INTERFACE;
	s32 retval = USB_WriteCtrlMsg(dev->usb_fd, bmRequestType, USBSTORAGE_RESET, 0, dev->interface, 0, NULL);
	if (retval < 0)
	{
		__set_tun_timer();
		return;
	}

	__tun_timer_set = false;

	// wait 6s, waking often to check if we should return early 
	int i;
	for (i = 0; i < 60; i++)
	{
		// we can get a sneak peek at GetDeviceChange result because we are
		// blocking the Slippi thread from processing it
		if (__slippi_thread_dirty && !__has_existing_device_after_change(venchangemsg->result))
			return;

		// same as SlippiFileWriter.c THREAD_CYCLE_TIME_MS
		mdelay(100);
	}


	// always try both
	USB_ClearHalt(dev->usb_fd, dev->ep_in);
	USB_ClearHalt(dev->usb_fd, dev->ep_out);
	__set_tun_timer();
	return;
}

void USBStorage_Open()
{
	sync_before_read((void*)0x132C1000, sizeof(important_storage_data));
	important_storage_data *d = (important_storage_data*)0x132C1000;

	__mounted_device.sector_size = d->sector_size;
	__mounted_device.sector_count = d->sector_count;
	__mounted_device.lun = d->lun;
	__mounted_device.vid = d->vid;
	__mounted_device.pid = d->pid;
	__mounted_device.tag = d->tag;
	__mounted_device.interface = d->interface;
	__mounted_device.usb_fd = d->usb_fd;
	__mounted_device.ep_in = d->ep_in;
	__mounted_device.ep_out = d->ep_out;

	usb_s_size = __mounted_device.sector_size;
	usb_s_cnt = __mounted_device.sector_count;

	__mounted = __mounted_device.vid != 0 || __mounted_device.pid != 0;
	if (__mounted)
		__set_tun_timer();

	if(transferbuffer == NULL)
		transferbuffer = (u8*)malloca(MAX_TRANSFER_SIZE_V5, 32);
}

static u32 __ven_change_thread()
{
	struct ipcmessage *msg = NULL;
	while(1)
	{
		mqueue_recv(venchangequeue, &msg, 0);
		mqueue_ack(msg, 0);
		__ioctl_running = false;

		// order actually matters here for thread safety
		__slippi_thread_dirty = true;
		__main_thread_dirty = true;
	}
	return 0;
}

s32 USBStorage_Startup(bool hotswap)
{
	if(__inited)
		return 0;

	ven_fd = USB_Initialize();
	if(ven_fd < 0)
		return ven_fd;

	if(cbw_buffer == NULL)
		cbw_buffer = (u8*)malloca(32,32);

	USBStorage_Open();

	if (hotswap)
	{
		memset32(AttachedDevices, 0, sizeof(usb_device_entry)*32);
		venchangeheap = (u8*)malloca(32,32);
		venchangequeue = mqueue_create(venchangeheap, 1);
		venchangemsg = (struct ipcmessage*)malloca(sizeof(struct ipcmessage), 32);
		venchange_thread = do_thread_create(__ven_change_thread, ((u32*)&__ven_change_stack_addr), ((u32)(&__ven_change_stack_size)), 0x78);
		thread_continue(venchange_thread);
	}

	__inited = true;
	return 0;
}
static u8 __cmd_and_autosense(important_storage_data *dev, int lun, u8 *buffer, u32 len, u8 *cb, u8 cbLen, u8 write, u32 *_dataResidue, u32 timeout);
static u8 __request_sense(important_storage_data *dev, int lun, u32 timeout, u8 original_cmd)
{
	if (TimerDiffMs(timeout) >= TIMEOUT_MS)
		return SCSI_SENSE_RET_FAILURE;
	u8 sense_cmd[] = {SCSI_REQUEST_SENSE, 0, 0, 0, SCSI_SENSE_REPLY_SIZE, 0};
	u8 sense_response[SCSI_SENSE_REPLY_SIZE];
	memset(sense_response, 0, SCSI_SENSE_REPLY_SIZE);
	if (!__cycle(dev, lun, sense_response, SCSI_SENSE_REPLY_SIZE, sense_cmd, 6, 0, NULL, NULL))
		return SCSI_SENSE_RET_RESET;
	
	u8 sense_key = sense_response[2] & 0x0f;
	u8 asc = sense_response[12];
	u8 ascq = sense_response[13];

	// for sense handling, try to match linux kernel
	// drivers/scsi/scsi_error.c scsi_check_sense
	// drivers/scsi/scsi_lib.c scsi_io_completion_action
	if (sense_key == SENSE_KEY_NO_SENSE || sense_key == SENSE_KEY_RECOVERED_ERROR)
		return SCSI_SENSE_RET_SUCCEEDED;

	if (sense_key == SENSE_KEY_NOT_READY)
	{
		// LU_NOT_READY
		if (asc == 0x04)
		{
			// LU_NOT_READY_INITIALIZING_COMMAND_REQUIRED
			if (ascq == 0x02)
			{
				u8 start_stop_cmd[] = {SCSI_START_STOP, 0, 0, 0, 1, 0};
				u8 scsi_cmd_ret = SCSI_CMD_RET_RETRY;

				// linux kernel just tries just twice so let's do that.
				// drivers/scsi/scsi_error.c scsi_eh_try_stu
				int i;
				for (i = 0; scsi_cmd_ret == SCSI_CMD_RET_RETRY && i < 2; i++)
					scsi_cmd_ret = __cmd_and_autosense(dev, lun, NULL, 0, start_stop_cmd, 6, 0, NULL, timeout);
				if (scsi_cmd_ret != SCSI_CMD_RET_SUCCESS)
					return SCSI_SENSE_RET_RESET;
			}

			switch (ascq)
			{
				case 0x01: // LU_IS_IN_PROCESS_OF_BECOMING_READY
				case 0x04: // LU_NOT_READY_FORMAT_IN_PROGRESS
				case 0x05: // LU_NOT_READY_REBUILD_IN_PROGRESS
				case 0x06: // LU_NOT_READY_RECALCULATION_IN_PROGRESS
				case 0x07: // LU_NOT_READY_OP_IN_PROGRESS
				case 0x08: // LU_NOT_READY_LONG_WRITE_IN_PROGRESS
				case 0x09: // LU_NOT_READY_SELFTEST_IN_PROGRESS
				case 0x0A: // LU_NOT_ACCESSIBLE_ASYMMETRIC_ACCESS_STATE_TRANSITION
				case 0x11: // LU_NOT_READY_NOTIFY_REQUIRED
				case 0x14: // LU_NOT_READY_SPACE_ALLOCATION_IN_PROGRESS
				case 0x1A: // LU_NOT_READY_START_STOP_UNIT_COMMAND_IN_PROGRESS
				case 0x1B: // LU_NOT_READY_SANITIZE_IN_PROGRESS
				case 0x1D: // LU_NOT_READY_CONFIG_IN_PROGRESS
					return SCSI_SENSE_RET_RETRY;
				default:
					return SCSI_SENSE_RET_FAILURE;
			}
		}
		return SCSI_SENSE_RET_FAILURE;
	}

	if (sense_key == SENSE_KEY_MEDIUM_ERROR)
	{
		switch (asc)
		{
			case 0x11: // UNRECOVERED_READ_ERROR
			case 0x13: // ADDRESS_MARK_NOT_FOUND_FOR_DATA_FIELD
			case 0x14: // RECORDED_ENTITY_NOT_FOUND
				return SCSI_SENSE_RET_FAILURE;
			default:
				return SCSI_SENSE_RET_RETRY;
		}
	}

	if (sense_key == SENSE_KEY_ILLEGAL_REQUEST)
	{
		// flash media may not support START_STOP, treat this as success
		if (original_cmd == SCSI_START_STOP)
			return SCSI_SENSE_RET_SUCCEEDED;

		return SCSI_SENSE_RET_FAILURE;
	}

	if (sense_key == SENSE_KEY_UNIT_ATTENTION)
		return SCSI_SENSE_RET_RETRY;
	
	if (sense_key == SENSE_KEY_ABORTED_COMMAND)
	{
		// ID_CRC_OR_ECC_ERROR
		if (asc == 0x10)
			return SCSI_SENSE_RET_SUCCEEDED;

		// INSUFFICIENT_TIME_FOR_OPERATION
		if (asc == 0x2E)
			return SCSI_SENSE_RET_FAILURE;

		return SCSI_SENSE_RET_RETRY;
	}

	if (sense_key == SENSE_KEY_COMPLETED)
	{
		// DATA_CURRENTLY_UNAVAILABLE
		if (asc == 0x55 && ascq == 0x0A)
			return SCSI_SENSE_RET_FAILURE;

		return SCSI_SENSE_RET_SUCCEEDED;
	}

	return SCSI_SENSE_RET_FAILURE;
}

static u8 __cmd_and_autosense(important_storage_data *dev, int lun, u8 *buffer, u32 len, u8 *cb, u8 cbLen, u8 write, u32 *_dataResidue, u32 timeout)
{
	u8 status;
	if (!__cycle(dev, lun, buffer, len, cb, cbLen, write, &status, _dataResidue))
	{
		__usbstorage_reset(dev);
		return SCSI_CMD_RET_FAILURE;
	}
	if (status == 0)
		return SCSI_CMD_RET_SUCCESS;
	if (status == 1)
	{
		switch (__request_sense(dev, lun, timeout, cb[0])) {
			case SCSI_SENSE_RET_SUCCEEDED:
				return SCSI_CMD_RET_SUCCESS;
			case SCSI_SENSE_RET_RETRY:
				return SCSI_CMD_RET_RETRY;
			case SCSI_SENSE_RET_RESET:
				__usbstorage_reset(dev);
			case SCSI_SENSE_RET_FAILURE:
			default:
				return SCSI_CMD_RET_FAILURE;
		}
	}
	if (status == 2)
	{
		__usbstorage_reset(dev);
		return SCSI_CMD_RET_FAILURE;
	}
	return SCSI_CMD_RET_FAILURE;
}

bool USBStorage_ReadSectors(u32 sector, u32 numSectors, void *buffer)
{
	if (!__mounted)
		return false;

	u32 length = numSectors * __mounted_device.sector_size;
	u8 cmd[] = {
		SCSI_READ_10,
		0,
		sector >> 24,
		sector >> 16,
		sector >>  8,
		sector,
		0,
		numSectors >> 8,
		numSectors,
		0
	};
	u32 timeout = read32(HW_TIMER);
	while (true)
	{
		u8 scsi_cmd_ret =
			__cmd_and_autosense(
				&__mounted_device,
				__mounted_device.lun,
				buffer,
				length,
				cmd,
				sizeof(cmd),
				0,
				NULL,
				timeout
			);
		if (scsi_cmd_ret == SCSI_CMD_RET_FAILURE)
			return false;
		if (scsi_cmd_ret == SCSI_CMD_RET_SUCCESS)
			return true;
	}
}

bool USBStorage_WriteSectors(u32 sector, u32 numSectors, const void *buffer)
{
	if (!__mounted)
		return false;

	u32 length = numSectors * __mounted_device.sector_size;
	u8 cmd[] = {
		SCSI_WRITE_10,
		0,
		sector >> 24,
		sector >> 16,
		sector >> 8,
		sector,
		0,
		numSectors >> 8,
		numSectors,
		0
	};
	u32 timeout = read32(HW_TIMER);
	while (true)
	{
		u8 scsi_cmd_ret =
			__cmd_and_autosense(
				&__mounted_device,
				__mounted_device.lun,
				(u8*)buffer,
				length,
				cmd,
				sizeof(cmd),
				1,
				NULL,
				timeout
			);
		if (scsi_cmd_ret == SCSI_CMD_RET_FAILURE)
			return false;
		if (scsi_cmd_ret == SCSI_CMD_RET_SUCCESS)
			return true;
	}
}

void USBStorage_Close()
{
	__mounted_device.lun = 0;
	__mounted_device.vid = 0;
	__mounted_device.pid = 0;

	if(transferbuffer != NULL)
	{
		free(transferbuffer);
		transferbuffer = NULL;
	}
	__mounted = false;
}

void USBStorage_Shutdown(void)
{
	if(__inited == false)
		return;

	if (__mounted_device.vid != 0 || __mounted_device.pid != 0)
		USBStorage_Close();

	USB_Deinitialize();

	if(cbw_buffer != NULL)
	{
		free(cbw_buffer);
		cbw_buffer = NULL;
	}
	__inited = false;
}

// see libogc/usb.c: __find_next_endpoint
static u32 __find_next_endpoint(u8 *buffer,s32 size,u8 align)
{
	u8 *ptr = buffer;

	while(size>2 && buffer[0]) { // abort if buffer[0]==0 to avoid getting stuck
		if(buffer[1]==USB_DT_ENDPOINT || buffer[1]==USB_DT_INTERFACE)
			break;

		size -= (buffer[0]+align)&~align;
		buffer += (buffer[0]+align)&~align;
	}

	return (buffer - ptr);
}

static bool __setValidLun(important_storage_data *dev, int max_lun)
{
	u8 scsi_cmd_ret;
	u32 timeout;
	
	u32 sector_count;
	u32 sector_size;

	// find the correct LUN. max_lun is the maximum LUN index, not the number of LUNs
	int lun;
	bool found_lun = false;
	for (lun = 0; lun <= max_lun; lun++)
	{
		timeout = read32(HW_TIMER);
		u8 inquiry_response[36];
		while(true)
		{
			u8 test_cmd[] = {SCSI_TEST_UNIT_READY, 0, 0, 0, 0, 0};
			scsi_cmd_ret = __cmd_and_autosense(dev, lun, NULL, 0, test_cmd, 6, 0, NULL, timeout);
			if (scsi_cmd_ret == SCSI_CMD_RET_FAILURE)
				return false;
			if (scsi_cmd_ret == SCSI_CMD_RET_RETRY)
				continue;

			u8 inquiry_cmd[] = {SCSI_INQUIRY, 0, 0, 0, 36, 0};
			memset(inquiry_response, 0, 36);
			scsi_cmd_ret = __cmd_and_autosense(dev, lun, inquiry_response, 36, inquiry_cmd, 6, 0, NULL, timeout);
			if (scsi_cmd_ret == SCSI_CMD_RET_FAILURE)
				return false;
			if (scsi_cmd_ret == SCSI_CMD_RET_SUCCESS)
				break;
		}

		if ((*inquiry_response & 0x1f) == 0)
		{
			found_lun = true;
			break;
		}
	}
	// If you don’t find anything matching, just stick with LUN 0 in case the inquiry data is wrong.
	if (!found_lun)
		lun = 0;

	timeout = read32(HW_TIMER);
	u32 read_capacity_response[2];
	while(true)
	{
		u8 read_capacity_cmd[10] = {SCSI_READ_CAPACITY, 0, 0, 0, 0, 0, 0, 0, 0, 0};
		memset(read_capacity_response, 0, 8);
		scsi_cmd_ret = __cmd_and_autosense(dev, lun, (u8*)read_capacity_response, 8, read_capacity_cmd, 10, 0, NULL, timeout);
		if (scsi_cmd_ret == SCSI_CMD_RET_FAILURE)
			return false;
		if (scsi_cmd_ret == SCSI_CMD_RET_SUCCESS)
			break;
	}

	sector_count = read_capacity_response[0] + 1;
	sector_size = read_capacity_response[1];
	// require at least 512 byte sectors and greater than 32MB capacity
	// 32MB may not be being big enough to record a whole doubles set
	// and bigger drives are extremely unlikely to require READ/WRITE (6)
	// instead of (10)
	if (sector_size < 512 || sector_count * sector_size <= (1 << 25))
		return false;

	timeout = read32(HW_TIMER);
	u8 mode_sense_response[192];
	u8 mode_sense_cmd[6] = {SCSI_MODE_SENSE_6, 0, 0x3f, 0, 192, 0};
	memset(mode_sense_response, 0, 192);
	scsi_cmd_ret = __cmd_and_autosense(dev, lun, mode_sense_response, 192, mode_sense_cmd, 6, 0, NULL, timeout);
	if (scsi_cmd_ret == SCSI_CMD_RET_SUCCESS && (mode_sense_response[2] & 0x80))
	{
		// write-protected so we can't use it
		// we only use this codepath for replay writing (not disk reading)
		return false;
	}

	dev->sector_count = sector_count;
	dev->sector_size = sector_size;
	dev->lun = lun;
	return true;
}

// see libogc/usbstorage.c: __usbstorage_IsInserted
bool __has_device_after_change()
{
	u32 num_attached_devices = venchangemsg->result;
	if (num_attached_devices == 0)
	{
		__mounted = false;
		return false;
	}

	// If already have a device, return if it's still present
	if (__mounted)
	{
		if (__has_existing_device_after_change(num_attached_devices))
			return true;

		__mounted = false;
	}

	int i;
	s32 suspend_resume_buf[8] ALIGNED(32);
	memset(suspend_resume_buf, 0, sizeof(s32) * 8);
	u32 get_dev_params_in[8] ALIGNED(32);
	memset(get_dev_params_in, 0, sizeof(u32) * 8);
	u8 get_dev_params_out[GETDEVPARAMS_OUT_SIZE] ALIGNED(32);
	usb_devdesc *udd = NULL;
	usb_configurationdesc *ucd = NULL;
	usb_interfacedesc *uid = NULL;
	usb_endpointdesc *ued = NULL;
	for (i = 0; i < num_attached_devices; i++)
	{
		// known device USB LAN
		if (AttachedDevices[i].vid == 0x0b95 && AttachedDevices[i].pid == 0x7720)
			continue;

		// see libogc/usb.c: USBV5_SuspendResume
		suspend_resume_buf[0] = AttachedDevices[i].device_id;
		suspend_resume_buf[2] = 1;
		IOS_Ioctl(ven_fd, USBV5_IOCTL_SUSPEND_RESUME, suspend_resume_buf, 32, NULL, 0);

		// see libogc/usb.c: USBV5_GetDescriptors
		get_dev_params_in[0] = AttachedDevices[i].device_id;
		get_dev_params_in[2] = 0;
		memset(get_dev_params_out, 0, GETDEVPARAMS_OUT_SIZE);
		s32 retval = IOS_Ioctl(ven_fd, USBV5_IOCTL_GETDEVPARAMS, get_dev_params_in, 32, get_dev_params_out, GETDEVPARAMS_OUT_SIZE);
		if (retval == IPC_OK)
		{
			u8 *next = get_dev_params_out + GETDEVPARAMS_DESC_OFFSET;
			udd = (usb_devdesc*)next;
			next += (udd->bLength+3)&~3;

			// "very few devices have more than 1 configuration" - https://www.beyondlogic.org/usbnutshell/usb5.shtml
			// also, GETDEVPARAMS_OUT_SIZE 0xC0 is sized exactly for 1 configuration with 1 interface with up to 16 endpoints
			// so assume only one configuration
			ucd = (usb_configurationdesc*)next;
			next += (ucd->bLength+3)&~3;
			if (ucd->bNumInterfaces == 0)
				continue;

			// "IOS presents each interface as a different device" - libogc/usb.c
			// so assume only one interface
			uid = (usb_interfacedesc*)next;
			next += (uid->bLength+3)&~3;

			if (uid->bInterfaceClass == USB_CLASS_MASS_STORAGE && uid->bInterfaceProtocol == MASS_STORAGE_BULK_ONLY && uid->bNumEndpoints >= 2)
			{
				u16 extra_size = __find_next_endpoint(next, get_dev_params_out + GETDEVPARAMS_OUT_SIZE - next, 3);
				if (extra_size > 0)
					next += extra_size;

				u8 endpoint_in = 0;
				u8 endpoint_out = 0;
				int iEndpoint;
				for (iEndpoint = 0; iEndpoint < uid->bNumEndpoints; iEndpoint++)
				{
					ued = (usb_endpointdesc*)next;
					next += (ued->bLength+3)&~3;
					if (ued->bmAttributes != USB_ENDPOINT_BULK)
						continue;

					if (ued->bEndpointAddress & USB_ENDPOINT_IN)
						endpoint_in = ued->bEndpointAddress;
					else
						endpoint_out = ued->bEndpointAddress;
				}

				if (endpoint_in != 0 && endpoint_out != 0)
				{
					important_storage_data new_device;
					new_device.vid = AttachedDevices[i].vid;
					new_device.pid = AttachedDevices[i].pid;
					new_device.tag = TAG_START;
					new_device.interface = uid->bInterfaceNumber;
					new_device.usb_fd = AttachedDevices[i].device_id;
					new_device.ep_in = endpoint_in;
					new_device.ep_out = endpoint_out;

					// Even though (we assume) the device has only one configuration, we need to explicitly select it.
					u8 bmRequestType = USB_CTRLTYPE_DIR_HOST2DEVICE | USB_CTRLTYPE_TYPE_STANDARD | USB_CTRLTYPE_REC_DEVICE;
					retval = USB_WriteCtrlMsg(new_device.usb_fd, bmRequestType, USB_REQ_SETCONFIG, ucd->bConfigurationValue, 0, 0, NULL);

					bmRequestType = USB_CTRLTYPE_DIR_DEVICE2HOST | USB_CTRLTYPE_TYPE_CLASS | USB_CTRLTYPE_REC_INTERFACE;
					u8 max_lun ALIGNED(32) = 0;
					retval = USB_ReadCtrlMsg(new_device.usb_fd, bmRequestType, USBSTORAGE_GET_MAX_LUN, 0, new_device.interface, 1, &max_lun);
					if (__setValidLun(&new_device, max_lun))
					{
						memcpy(&__mounted_device, &new_device, sizeof(important_storage_data));
						usb_s_size = __mounted_device.sector_size;
						usb_s_cnt = __mounted_device.sector_count;
						__mounted = true;
						return true;
					}
				}
			}
		}
	}
	return false;
}

void __poll_test_unit_ready()
{
	if (!__mounted)
		return;

  u32 timeout = read32(HW_TIMER);
	u8 test_cmd[] = {SCSI_TEST_UNIT_READY, 0, 0, 0, 0, 0};
	__cmd_and_autosense(&__mounted_device, __mounted_device.lun, NULL, 0, test_cmd, 6, 0, NULL, timeout);
}

// Call periodically from only the main thread
void USBStorage_UpdateRegisters_MainThread(void)
{
	if (__main_thread_dirty)
	{
		IOS_Ioctl(ven_fd, USBV5_IOCTL_ATTACHFINISH, NULL, 0, NULL, 0);
		__main_thread_dirty = false;
	}

	if (!__main_thread_dirty && !__slippi_thread_dirty && !__ioctl_running)
	{
		IOS_IoctlAsync(ven_fd, USBV5_IOCTL_GETDEVICECHANGE, NULL, 0, AttachedDevices, 0x180, venchangequeue, venchangemsg);
		__ioctl_running = true;
	}
}

// Call periodically from only the slippi thread
bool USBStorage_IsInserted_SlippiThread(void)
{
	if (__mounted && __tun_timer_set && TimerDiffMs(__tun_timer) >= TUN_POLL_TIME_MS)
	{
		__poll_test_unit_ready();
		__set_tun_timer();
	}

	if (__slippi_thread_dirty)
	{
		bool retval = __has_device_after_change();
		__slippi_thread_dirty = false;
		return retval;
	}

	return __mounted;
}
