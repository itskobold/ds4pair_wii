#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fat.h>
#include <dirent.h>
#include <wiiuse/wpad.h>
#include "utils.h"

/*
config file (list of paired DS4 controllers):
	offset  |  size  |  value
	   0    |   4    |  number of paired devices (u32, big endian)
	   4    |   6    |  BT MAC of the 1st device
	  4+6*i |   6    |  BT MAC of the i-th device

Older versions of this tool wrote a bare 6-byte MAC (no count); such a file
is read as a one-entry list and rewritten in the format above.
*/
#define CONF_MAX_DEVICES 16
static const char conf_file[] ATTRIBUTE_ALIGN(32) = "/shared2/sys/ds4wiibt.dat";

int run = 1;
static volatile int bd_addr_read = 0;
static volatile s32 bd_addr_result = 0;

/* DMA buffer for USB control transfers: 32-byte aligned and a whole number
 * of cache lines, so IOS cache maintenance never touches unrelated data. */
static u8 ctrl_buf[64] ATTRIBUTE_ALIGN(32);

/* HID interface number of the DS4 (interfaces 0-2 are USB audio on both the
 * CUH-ZCT1 and CUH-ZCT2). Detected from the descriptors when possible. */
#define DS4_DEFAULT_HID_IFACE 3
static u16 ds4_iface = DS4_DEFAULT_HID_IFACE;
static int heap_id = -1;
static void *xfb = NULL;
static GXRModeObj *rmode = NULL;

static void power_cb(void)
{
	run = 0;
}

static void reset_cb(u32 irq, void *ctx)
{
	run = 0;
}

void init_stuff()
{
	SYS_SetResetCallback(reset_cb);
	SYS_SetPowerCallback(power_cb);
	fatInitDefault();
	init_video();
	WPAD_Init();
	PAD_Init();
	heap_id = iosCreateHeap(4096);
	/* Current libogc no longer brings up USB on its own: without this the
	 * USB heap is never created and /dev/usb/ven + /dev/usb/hid (IOS58's
	 * USBv5 interfaces, where the DS4 lives) are never opened, so no USB
	 * device can be listed or talked to. */
	s32 ret = USB_Initialize();
	if (ret < 0)
		printf("USB_Initialize failed: %d\n", ret);
}

static int is_ds4(const usb_device_entry *de)
{
	return de->vid == SONY_VID && (de->pid == DS4_PID || de->pid == DS4_2_PID);
}

/* Look for the DS4 among HID-class devices first (on IOS58 each interface is
 * presented as its own device, and the DS4's HID interface is on
 * /dev/usb/hid), then among all devices as a fallback. */
static int find_ds4(usb_device_entry *out)
{
	static const u8 classes[] = { USB_CLASS_HID, 0 };
	usb_device_entry dev_entry[16];
	int c, i;

	for (c = 0; c < (int)(sizeof(classes) / sizeof(classes[0])); c++) {
		u8 dev_count = 0;
		s32 ret = USB_GetDeviceList(dev_entry, 16, classes[c], &dev_count);
		if (ret < 0) {
			printf("Error getting USB device list: %d\n", ret);
			continue;
		}
		for (i = 0; i < dev_count && i < 16; i++) {
			if (is_ds4(&dev_entry[i])) {
				*out = dev_entry[i];
				return 1;
			}
		}
		if (c == (int)(sizeof(classes) / sizeof(classes[0])) - 1) {
			printf("USB devices seen (%d):", dev_count);
			for (i = 0; i < dev_count && i < 16; i++)
				printf(" %04x:%04x", dev_entry[i].vid, dev_entry[i].pid);
			printf("\n");
		}
	}
	return 0;
}

static u16 find_hid_interface(s32 fd)
{
	usb_devdesc desc;
	u16 iface = DS4_DEFAULT_HID_IFACE;
	int c, i, found = 0;

	memset(&desc, 0, sizeof(desc));
	if (USB_GetDescriptors(fd, &desc) < 0)
		return iface;

	for (c = 0; c < desc.bNumConfigurations && desc.configurations && !found; c++) {
		usb_configurationdesc *ucd = &desc.configurations[c];
		for (i = 0; i < ucd->bNumInterfaces && ucd->interfaces; i++) {
			if (ucd->interfaces[i].bInterfaceClass == USB_CLASS_HID) {
				iface = ucd->interfaces[i].bInterfaceNumber;
				found = 1;
				break;
			}
		}
	}
	USB_FreeDescriptors(&desc);
	return iface;
}

void find_and_set_mac()
{
	struct bd_addr bdaddr;
	int i;

	bd_addr_read = 0;
	bd_addr_result = 0;
	memset(&bdaddr, 0, sizeof(bdaddr));
	BTE_ReadBdAddr(&bdaddr, bte_read_bdaddr_cb);

	//Wait until we get the callback (but don't hang forever)
	for (i = 0; i < 3000 && !bd_addr_read; i++) usleep(1000);
	if (!bd_addr_read || bd_addr_result < 0) {
		printf("Could not read the Wii's Bluetooth address (%d).\n", (int)bd_addr_result);
		return;
	}

	printf("Wii local BD MAC: ");
	print_mac(bdaddr.addr);
	printf("\n");

	//Find the DS4 controller
	usb_device_entry de;
	if (!find_ds4(&de)) {
		printf("No controller found on USB busses.\n");
		printf("Plug it in, wait a couple of seconds and press A again.\n");
		return;
	}
	printf("DS4 found (%04x:%04x).\n", de.vid, de.pid);

	s32 fd;
	s32 ret = USB_OpenDevice(de.device_id, de.vid, de.pid, &fd);
	if (ret < 0) {
		printf("Could not open the DS4: %d\n", ret);
		return;
	}

	ds4_iface = find_hid_interface(fd);
	printf("Using HID interface %u.\n", ds4_iface);

	unsigned char paired[6] = {0}, ds4_mac[6] = {0};
	ret = get_bdaddrs(fd, paired, ds4_mac);
	if (ret < 0) {
		printf("Could not read the controller's addresses: %d\n", ret);
		goto out;
	}
	printf("Controller's bluetooth MAC address: ");
	print_mac(ds4_mac);
	printf("\n");
	printf("\nCurrent controller paired address: ");
	print_mac(paired);
	printf("\n");

	//Write the MAC to the NAND
	ret = config_add_mac(ds4_mac);
	if (ret > 0)
		printf("DS4 MAC added to the config file!\n");
	else if (ret == 0)
		printf("DS4 MAC already in the config file.\n");

	if (memcmp(bdaddr.addr, paired, 6) == 0) {
		printf("\n\nAddress is already set!\n");
		goto out;
	}

	u8 mac[6] = {0};
	int attempt, ok = 0;
	for (attempt = 1; attempt <= 3 && !ok; attempt++) {
		printf("\nSetting the pair address (attempt %d)...", attempt);
		ret = set_paired_mac(fd, bdaddr.addr);
		if (ret < 0) {
			printf(" failed: %d", ret);
			usleep(250 * 1000);
			continue;
		}
		/* give the controller a moment to commit it before reading back */
		usleep(250 * 1000);
		memset(mac, 0, sizeof(mac));
		ret = get_bdaddrs(fd, mac, NULL);
		ok = (ret >= 0 && memcmp(bdaddr.addr, mac, 6) == 0);
	}
	printf("\nController's pair address is now: ");
	print_mac(mac);

	if (ok) {
		printf("\n\nAddress set correctly!\n");
		printf("To avoid it connecting to the Wii by accident, turn the controller\n");
		printf("off (hold PS for 10 s) before unplugging it. Apps that don't support\n");
		printf("the DS4 (e.g. WiiFlow) can crash if it connects to them.\n");
	} else {
		printf("\n\nPair MAC Address could not be set correctly.\n");
		printf("The controller ignored the request. This happens when it is still\n");
		printf("connected over Bluetooth to another device (PC, Mac, PS4, phone):\n");
		printf("turn Bluetooth off there or disconnect the controller, unplug it,\n");
		printf("hold PS for 10 s to power it off, plug it back in and press A.\n");
	}

out:
	USB_CloseDevice(&fd);
	printf("\nPress A to pair another controller, or HOME to exit.\n");
}

static u8 conf_buf[128] ATTRIBUTE_ALIGN(32); /* >= 4 + 6*CONF_MAX_DEVICES */

/* Reads the controller list into macs[]. Returns the number of entries
 * (0 if the file doesn't exist or is empty/unrecognised). */
static int config_read_list(u8 macs[][6])
{
	int count = 0, i;
	s32 fd = ISFS_Open(conf_file, ISFS_OPEN_READ);
	if (fd < 0)
		return 0;

	memset(conf_buf, 0, sizeof(conf_buf));
	s32 n = ISFS_Read(fd, conf_buf, sizeof(conf_buf));
	ISFS_Close(fd);

	if (n == 6) {
		/* legacy file: a single bare MAC */
		memcpy(macs[0], conf_buf, 6);
		return 1;
	}
	if (n < 4)
		return 0;

	count = (conf_buf[0] << 24) | (conf_buf[1] << 16) | (conf_buf[2] << 8) | conf_buf[3];
	if (count < 0 || count > CONF_MAX_DEVICES || 4 + 6 * count > n) {
		printf("Config file looks corrupt (%d entries, %d bytes); starting a new list.\n",
			count, (int)n);
		return 0;
	}
	for (i = 0; i < count; i++)
		memcpy(macs[i], &conf_buf[4 + 6 * i], 6);
	return count;
}

static int config_write_list(u8 macs[][6], int count)
{
	int i, len = 4 + 6 * count;
	s32 fd, ret;

	memset(conf_buf, 0, sizeof(conf_buf));
	conf_buf[0] = (count >> 24) & 0xFF;
	conf_buf[1] = (count >> 16) & 0xFF;
	conf_buf[2] = (count >> 8) & 0xFF;
	conf_buf[3] = count & 0xFF;
	for (i = 0; i < count; i++)
		memcpy(&conf_buf[4 + 6 * i], macs[i], 6);

	/* Recreate the file so no stale bytes remain past the new end. */
	ISFS_Delete(conf_file);
	ret = ISFS_CreateFile(conf_file, 0, ISFS_OPEN_RW, ISFS_OPEN_RW, ISFS_OPEN_RW);
	if (ret < 0) {
		printf("Error creating \"%s\" : %d\n", conf_file, ret);
		return -1;
	}
	fd = ISFS_Open(conf_file, ISFS_OPEN_RW);
	if (fd < 0) {
		printf("Error opening \"%s\" : %d\n", conf_file, fd);
		return -1;
	}
	ret = ISFS_Write(fd, conf_buf, len);
	ISFS_Close(fd);
	if (ret != len) {
		printf("Error writing \"%s\" : %d\n", conf_file, ret);
		return -1;
	}
	return 0;
}

//Adds this mac to the list of paired controllers in the config file.
//Returns 1 if it was added, 0 if it was already listed, -1 on error.
int config_add_mac(const uint8_t *mac)
{
	u8 macs[CONF_MAX_DEVICES][6];
	int count, i, ret;

	ISFS_Initialize();
	count = config_read_list(macs);

	for (i = 0; i < count; i++) {
		if (memcmp(macs[i], mac, 6) == 0) {
			ISFS_Deinitialize();
			printf("Paired controllers in config: %d\n", count);
			return 0;
		}
	}

	if (count == CONF_MAX_DEVICES) {
		/* list full: drop the oldest entry */
		printf("Config list full, forgetting ");
		print_mac(macs[0]);
		printf("\n");
		memmove(macs[0], macs[1], 6 * (CONF_MAX_DEVICES - 1));
		count--;
	}
	memcpy(macs[count++], mac, 6);

	ret = config_write_list(macs, count);
	ISFS_Deinitialize();
	if (ret < 0)
		return -1;

	printf("Paired controllers in config: %d\n", count);
	for (i = 0; i < count; i++) {
		printf("  %d: ", i + 1);
		print_mac(macs[i]);
		printf("\n");
	}
	return 1;
}

int set_paired_mac(int fd, unsigned char *mac)
{
	/* Feature report 0x13: host BD_ADDR (little endian) + 16-byte link key */
	const u16 len = 23;
	memset(ctrl_buf, 0, sizeof(ctrl_buf));
	ctrl_buf[0] = 0x13;
	ctrl_buf[1] = mac[5];
	ctrl_buf[2] = mac[4];
	ctrl_buf[3] = mac[3];
	ctrl_buf[4] = mac[2];
	ctrl_buf[5] = mac[1];
	ctrl_buf[6] = mac[0];
	return USB_WriteCtrlMsg(fd,
		USB_REQTYPE_INTERFACE_SET,
		USB_REQ_SETCONFIG,             /* HID SET_REPORT (0x09) */
		(USB_REPTYPE_FEATURE<<8) | 0x13,
		ds4_iface,
		len,
		ctrl_buf);
}

int get_link_key(int fd, unsigned char *link_key)
{
	memset(ctrl_buf, 0, sizeof(ctrl_buf));
	int ret = USB_ReadCtrlMsg(fd,
		USB_REQTYPE_INTERFACE_GET,
		USB_REQ_CLEARFEATURE,          /* HID GET_REPORT (0x01) */
		(USB_REPTYPE_FEATURE<<8) | 0x13,
		ds4_iface,
		0x10,
		ctrl_buf);

	int i;
	for(i = 0; i < ret && i < 0x10; i++) {
		link_key[i] = ctrl_buf[i];
	}
	return ret;
}

int get_bdaddrs(int fd, unsigned char *paired_mac, unsigned char *ds4_mac)
{
	/* Feature report 0x12: [0x12][DS4 addr x6][3 bytes][host addr x6], LE */
	memset(ctrl_buf, 0, sizeof(ctrl_buf));
	int ret = USB_ReadCtrlMsg(fd,
		USB_REQTYPE_INTERFACE_GET,
		USB_REQ_CLEARFEATURE,          /* HID GET_REPORT (0x01) */
		(USB_REPTYPE_FEATURE<<8) | 0x12,
		ds4_iface,
		0x10,
		ctrl_buf);
	if (ret < 0)
		return ret;

	u8 *buf = ctrl_buf;
	if (paired_mac) {
		paired_mac[0] = buf[15];
		paired_mac[1] = buf[14];
		paired_mac[2] = buf[13];
		paired_mac[3] = buf[12];
		paired_mac[4] = buf[11];
		paired_mac[5] = buf[10];
	}
	if (ds4_mac) {
		ds4_mac[0] = buf[6];
		ds4_mac[1] = buf[5];
		ds4_mac[2] = buf[4];
		ds4_mac[3] = buf[3];
		ds4_mac[4] = buf[2];
		ds4_mac[5] = buf[1];
	}

	return ret;
}


int bte_read_bdaddr_cb(s32 result, void *userdata)
{
	bd_addr_result = result;
	bd_addr_read = 1;
	return 1;
}

void print_mac(uint8_t *mac)
{
	printf("%02X:%02X:%02X:%02X:%02X:%02X",mac[0],mac[1],mac[2],mac[3],mac[4],mac[5]);
}

void init_video()
{
	VIDEO_Init();
	rmode = VIDEO_GetPreferredMode(NULL);
	xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
	console_init(xfb,20,20,rmode->fbWidth,rmode->xfbHeight,rmode->fbWidth*VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(rmode);
	VIDEO_SetNextFramebuffer(xfb);
	VIDEO_SetBlack(FALSE);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if(rmode->viTVMode&VI_NON_INTERLACE) VIDEO_WaitVSync();
	printf("\x1b[1;0H");
}

/* fakemote's diagnostic log (saved when Share + Options is held on a
 * Bluetooth DS4): copied to the SD card for the person debugging it */
static const char log_file[] ATTRIBUTE_ALIGN(32) = "/shared2/sys/ds4wiibt.log";
static u8 log_buf[1024] ATTRIBUTE_ALIGN(32);

void copy_fakemote_log(void)
{
	s32 fd, n;
	FILE *f;

	ISFS_Initialize();
	fd = ISFS_Open(log_file, ISFS_OPEN_READ);
	if (fd < 0) {
		ISFS_Deinitialize();
		return;
	}
	n = ISFS_Read(fd, log_buf, sizeof(log_buf));
	ISFS_Close(fd);
	ISFS_Deinitialize();
	/* Nothing saved yet: the file is created empty */
	if (n < 32 || memcmp(log_buf, "DS4L", 4) != 0)
		return;

	f = fopen("sd:/ds4wiibt.log", "wb");
	if (!f) {
		printf("fakemote log found, but it couldn't be copied to the SD card\n\n");
		return;
	}
	fwrite(log_buf, 1, n, f);
	if (fclose(f) != 0) {
		printf("fakemote log found, but it couldn't be copied to the SD card\n\n");
		return;
	}
	printf("fakemote log (saved %u time(s)%s) copied to sd:/ds4wiibt.log\n\n",
	       ((log_buf[12] & 0x7F) << 24) | (log_buf[13] << 16) | (log_buf[14] << 8) | log_buf[15],
	       log_buf[12] & 0x80 ? ", kept" : "");
	/* Copied: a log fakemote marked to keep (the top bit of its saves count)
	 * may be overwritten by its routine saves again */
	if (log_buf[12] & 0x80) {
		log_buf[12] &= 0x7F;
		ISFS_Initialize();
		fd = ISFS_Open(log_file, ISFS_OPEN_WRITE);
		if (fd >= 0) {
			ISFS_Write(fd, log_buf, n);
			ISFS_Close(fd);
		}
		ISFS_Deinitialize();
	}
}

/* Clears the Wii's list of paired controllers (SYSCONF BT.DINF): the
 * synced Wii Remotes, the guest slots and the Balance Board. Only that entry
 * is changed, in place, and the file keeps its size: the rest of the
 * System Menu's settings are untouched. fakemote puts its two fake Wii
 * Remotes back the next time a game or app loads IOS58. */
static const char sysconf_file[] ATTRIBUTE_ALIGN(32) = "/shared2/sys/SYSCONF";
static u8 conf_buf2[0x4000] ATTRIBUTE_ALIGN(32);
static u8 sysconf_check[0x4000] ATTRIBUTE_ALIGN(32);

#define DINF_SIZE (1 + 16 * 0x46)

/* Returns the offset of BT.DINF's data, or -1 if the file isn't as expected */
static int find_bt_dinf(const u8 *c)
{
	int count, i;

	if (memcmp(c, "SCv0", 4) || memcmp(c + 0x4000 - 4, "SCed", 4))
		return -1;
	count = (c[4] << 8) | c[5];
	if (count <= 0 || 6 + 2 * count > 0x4000)
		return -1;
	for (i = 0; i < count; i++) {
		int off = (c[6 + 2 * i] << 8) | c[7 + 2 * i];
		int type, namelen, len;
		if (off < 6 || off + 1 + 32 + 2 > 0x4000)
			return -1;
		type = c[off] >> 5;
		namelen = (c[off] & 0x1f) + 1;
		if (namelen != 7 || memcmp(c + off + 1, "BT.DINF", 7))
			continue;
		/* A "big array": a 16-bit length that is the size minus one */
		len = ((c[off + 8] << 8) | c[off + 9]) + 1;
		if (type != 1 || len != DINF_SIZE || off + 10 + len > 0x4000 - 4)
			return -1;
		return off + 10;
	}
	return -1;
}

void clear_wii_pairings(void)
{
	s32 fd, n;
	int at, i, listed;

	ISFS_Initialize();
	fd = ISFS_Open(sysconf_file, ISFS_OPEN_READ);
	if (fd < 0) {
		printf("Could not open the Wii's settings (%d). Nothing changed.\n\n", fd);
		ISFS_Deinitialize();
		return;
	}
	n = ISFS_Read(fd, conf_buf2, sizeof(conf_buf2));
	ISFS_Close(fd);
	at = n == sizeof(conf_buf2) ? find_bt_dinf(conf_buf2) : -1;
	if (at < 0) {
		printf("The Wii's settings file isn't in the expected format. Nothing changed.\n\n");
		ISFS_Deinitialize();
		return;
	}

	listed = conf_buf2[at];
	printf("Controllers saved on this Wii: %d\n", listed);
	for (i = 0; i < listed && i < 10; i++) {
		const u8 *e = conf_buf2 + at + 1 + i * 0x46;
		char name[65];
		memcpy(name, e + 6, 64);
		name[64] = 0;
		printf("  %02x:%02x:%02x:%02x:%02x:%02x  %s\n", e[0], e[1], e[2], e[3], e[4], e[5], name);
	}

	memset(conf_buf2 + at, 0, DINF_SIZE);
	fd = ISFS_Open(sysconf_file, ISFS_OPEN_RW);
	if (fd < 0) {
		printf("Could not open the Wii's settings for writing (%d). Nothing changed.\n\n", fd);
		ISFS_Deinitialize();
		return;
	}
	n = ISFS_Write(fd, conf_buf2, sizeof(conf_buf2));
	ISFS_Close(fd);

	fd = ISFS_Open(sysconf_file, ISFS_OPEN_READ);
	if (fd >= 0) {
		ISFS_Read(fd, sysconf_check, sizeof(sysconf_check));
		ISFS_Close(fd);
	}
	ISFS_Deinitialize();
	if (n != sizeof(conf_buf2) || fd < 0 || memcmp(conf_buf2, sysconf_check, sizeof(conf_buf2))) {
		printf("Writing the Wii's settings failed (%d)!\n\n", n);
		return;
	}
	printf("\nAll pairings cleared. Re-sync your Wii Remotes from the Wii Menu with\n");
	printf("the red SYNC buttons. Bluetooth DS4s stay paired (that list is separate).\n\n");
}

/* Copies the Wii's list of paired controllers (SYSCONF BT.DINF, fakemote's
 * fake Wii Remotes included) into every emulated NAND on the SD card
 * (sd:/nands/NAME/shared2/sys/SYSCONF). A loader running a game or channel
 * from an emulated NAND (WiiFlow) gives it that NAND's list instead of the
 * Wii's, and fakemote only keeps the Wii's own one up to date. Only the list
 * changes; the file's previous version is kept as SYSCONF.bak. */
static u8 emu_conf[0x4000];
static u8 emu_check[0x4000];

static int read_sd_file(const char *path, u8 *buf, size_t size)
{
	FILE *f = fopen(path, "rb");
	size_t n;
	if (!f)
		return -1;
	n = fread(buf, 1, size, f);
	fclose(f);
	return n == size ? 0 : -1;
}

static int write_sd_file(const char *path, const u8 *buf, size_t size, const char *mode)
{
	FILE *f = fopen(path, mode);
	size_t n;
	if (!f)
		return -1;
	n = fwrite(buf, 1, size, f);
	if (fclose(f) != 0 || n != size)
		return -1;
	return 0;
}

void copy_pairings_to_emunands(void)
{
	char path[256], backup[256];
	struct dirent *ent;
	DIR *dir;
	s32 fd, n;
	int at, found = 0;

	ISFS_Initialize();
	fd = ISFS_Open(sysconf_file, ISFS_OPEN_READ);
	n = fd >= 0 ? ISFS_Read(fd, conf_buf2, sizeof(conf_buf2)) : fd;
	if (fd >= 0)
		ISFS_Close(fd);
	ISFS_Deinitialize();
	at = n == sizeof(conf_buf2) ? find_bt_dinf(conf_buf2) : -1;
	if (at < 0) {
		printf("Could not read the Wii's paired controllers (%d). Nothing changed.\n\n", n);
		return;
	}
	printf("The Wii has %d paired controller(s).\n", conf_buf2[at]);

	dir = opendir("sd:/nands");
	if (!dir) {
		printf("No emulated NANDs on the SD card (sd:/nands).\n\n");
		return;
	}
	while ((ent = readdir(dir)) != NULL) {
		int emu_at;
		if (ent->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "sd:/nands/%s/shared2/sys/SYSCONF", ent->d_name);
		if (read_sd_file(path, emu_conf, sizeof(emu_conf)) < 0)
			continue;
		found++;
		emu_at = find_bt_dinf(emu_conf);
		if (emu_at < 0) {
			printf("  %s: its settings file isn't in the expected format, skipped\n", ent->d_name);
			continue;
		}
		if (!memcmp(emu_conf + emu_at, conf_buf2 + at, DINF_SIZE)) {
			printf("  %s: already the same\n", ent->d_name);
			continue;
		}
		snprintf(backup, sizeof(backup), "%s.bak", path);
		if (write_sd_file(backup, emu_conf, sizeof(emu_conf), "wb") < 0) {
			printf("  %s: could not back its settings up, skipped\n", ent->d_name);
			continue;
		}
		memcpy(emu_conf + emu_at, conf_buf2 + at, DINF_SIZE);
		if (write_sd_file(path, emu_conf, sizeof(emu_conf), "r+b") < 0 ||
		    read_sd_file(path, emu_check, sizeof(emu_check)) < 0 ||
		    memcmp(emu_conf, emu_check, sizeof(emu_conf))) {
			printf("  %s: WRITING FAILED; the previous file is %s\n", ent->d_name, backup);
			continue;
		}
		printf("  %s: copied (%d controllers; previous file kept as SYSCONF.bak)\n",
		       ent->d_name, emu_conf[emu_at]);
	}
	closedir(dir);
	if (!found)
		printf("No emulated NAND with a settings file under sd:/nands.\n");
	printf("\n");
}
