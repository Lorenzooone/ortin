/***************************************************************************
 * Ortin (IS-NITRO management) (libortin)                                  *
 * ISNitro.cpp: IS-NITRO class.                                            *
 *                                                                         *
 * Copyright (c) 2020 by David Korth.                                      *
 * SPDX-License-Identifier: GPL-2.0-or-later                               *
 ***************************************************************************/

#include "ISNitro.hpp"

// C includes.
#include <unistd.h>	// FIXME: usleep() for Windows

// C includes. (C++ namespace)
#include <cassert>
#include <cstring>
#include <cstdio>
#include <ctime>

// C++ includes.
#include <algorithm>
#include <memory>
using std::unique_ptr;

#include "byteswap.h"
#include "utils.hpp"

// Debug ROM
#include "bins/debugger_code.h"

#define IS_DEVICE_REAL_SERIAL_NUMBER_SIZE 10

#define IS_NITRO_EMULATOR_DEVICE 1

struct is_device_usb_device {
	std::string name;
	std::string long_name;
	uint16_t vid;
	uint16_t pid;
	uint16_t default_config;
	uint16_t default_interface;
	uint16_t ep_in;
	uint16_t ep_out;
	uint16_t product_id;
	uint16_t manufacturer_id;
	uint32_t device_type;
	bool do_pipe_clear_reset;
};

static const is_device_usb_device usb_is_nitro_emu_common_desc = {
.name = "ISNE", .long_name = "IS Nitro Emulator",
.vid = 0x0f6e, .pid = 0x0404,
.default_config = 1, .default_interface = 0,
.ep_in = 2 | LIBUSB_ENDPOINT_IN, .ep_out = 1 | LIBUSB_ENDPOINT_OUT,
.product_id = 2, .manufacturer_id = 1, .device_type = IS_NITRO_EMULATOR_DEVICE,
.do_pipe_clear_reset = true
};

static const is_device_usb_device* all_usb_is_device_isne_desc[] = {
	&usb_is_nitro_emu_common_desc,
};

// Adapted from MIT cc3dsfs Code
void libusb_check_and_detach_kernel_driver(void* handle, int interface) {
	if(handle == NULL)
		return;
	libusb_device_handle* in_handle = (libusb_device_handle*)handle;
	int retval = libusb_kernel_driver_active(in_handle, interface);
	if(retval == 1)
		libusb_detach_kernel_driver(in_handle, interface);
}

// Adapted from MIT cc3dsfs Code
int libusb_check_and_set_configuration(void* handle, int wanted_configuration) {
	if(handle == NULL)
		return LIBUSB_ERROR_OTHER;
	libusb_device_handle* in_handle = (libusb_device_handle*)handle;
	int curr_configuration = 0;
	int result = libusb_get_configuration(in_handle, &curr_configuration);
	if(result != LIBUSB_SUCCESS)
		return result;
	if(curr_configuration != wanted_configuration)
		result = libusb_set_configuration(in_handle, wanted_configuration);
	return result;
}

// Adapted from MIT cc3dsfs Code
static bool is_device_libusb_setup_connection(libusb_device_handle* handle, const is_device_usb_device* usb_device_desc) {
	libusb_check_and_detach_kernel_driver(handle, usb_device_desc->default_interface);
	int result = libusb_check_and_set_configuration(handle, usb_device_desc->default_config);
	if(result != LIBUSB_SUCCESS)
		return false;
	libusb_check_and_detach_kernel_driver(handle, usb_device_desc->default_interface);
	if(libusb_claim_interface(handle, usb_device_desc->default_interface) != LIBUSB_SUCCESS)
		return false;
	if(usb_device_desc->do_pipe_clear_reset) {
		if(libusb_clear_halt(handle, usb_device_desc->ep_out) != LIBUSB_SUCCESS)
			return false;
		if(libusb_clear_halt(handle, usb_device_desc->ep_in) != LIBUSB_SUCCESS)
			return false;
	}
	return true;
}

// Adapted from MIT cc3dsfs Code
static int is_device_libusb_find_usable_device(ISNitro* obj, const is_device_usb_device* usb_device_desc, libusb_device *usb_device, libusb_device_descriptor *usb_descriptor, std::string wanted_serial, std::set<std::string>* serials_to_skip) {
	libusb_device_handle *handle = NULL;
	if((usb_descriptor->idVendor != usb_device_desc->vid) || (usb_descriptor->idProduct != usb_device_desc->pid))
		return LIBUSB_ERROR_NOT_FOUND;
	if((usb_descriptor->iManufacturer != usb_device_desc->manufacturer_id) || (usb_descriptor->iProduct != usb_device_desc->product_id))
		return LIBUSB_ERROR_NOT_FOUND;
	int result = libusb_open(usb_device, &handle);
	if((result < 0) || (handle == NULL))
		return result;
	if(is_device_libusb_setup_connection(handle, usb_device_desc)) {
		std::string read_serial = "";
		obj->setHandle(handle);
		result = obj->getSerial(&read_serial);
		if(result < 0) {
			libusb_release_interface(handle, usb_device_desc->default_interface);
			libusb_close(handle);
			obj->setHandle(nullptr);
			return result;
		}
		if((wanted_serial != "") && (wanted_serial != read_serial)) {
			libusb_release_interface(handle, usb_device_desc->default_interface);
			libusb_close(handle);
			obj->setHandle(nullptr);
			return result;
		}
		if((serials_to_skip != nullptr) && (serials_to_skip->find(read_serial) != serials_to_skip->end())) {
			libusb_release_interface(handle, usb_device_desc->default_interface);
			libusb_close(handle);
			obj->setHandle(nullptr);
			return result;
		}
	}
	else
		libusb_close(handle);
	return result;
}

/**
 * Initialize an IS-NITRO unit.
 * TODO: Enumerate IS-NITRO units and allow the user to select one.
 *
 * libusb context init/exit must be managed by the caller.
 *
 * @param ctx libusb_context. (nullptr for default)
 */
ISNitro::ISNitro(std::string wanted_serial, std::set<std::string>* serials_to_skip, libusb_context *ctx)
	: m_ctx(ctx)
{
	// Open an IS-NITRO device.
	this->is_being_initialized = true;
	this->cached_serial = "";
	
	libusb_device **usb_devices;
	ssize_t num_devices = libusb_get_device_list(ctx, &usb_devices);
	libusb_device_descriptor usb_descriptor{};

	for(ssize_t i = 0; i < num_devices; i++) {
		int result = libusb_get_device_descriptor(usb_devices[i], &usb_descriptor);
		if(result < 0)
			continue;
		for (size_t j = 0; j < (sizeof(all_usb_is_device_isne_desc) / sizeof(all_usb_is_device_isne_desc[0])); j++) {
			result = is_device_libusb_find_usable_device(this, all_usb_is_device_isne_desc[j], usb_devices[i], &usb_descriptor, wanted_serial, serials_to_skip);
			if (result != LIBUSB_ERROR_NOT_FOUND) {
				/*
				if (result == LIBUSB_ERROR_ACCESS)
					no_access_elems[j] = true;
				if (result == LIBUSB_ERROR_NOT_SUPPORTED)
					not_supported_elems[j] = true;
				*/
				break;
			}
		}
		if(this->m_device != nullptr)
			break;
	}

	if(num_devices >= 0)
		libusb_free_device_list(usb_devices, 1);

	if(this->m_device == nullptr)
		this->cached_serial = "";

	this->is_being_initialized = false;
}

ISNitro::~ISNitro()
{
	if (this->m_device) {
		libusb_release_interface(this->m_device, 0);
		libusb_close(this->m_device);
		this->m_device = nullptr;
	}
}

void ISNitro::setHandle(void* handle) {
	if(!this->is_being_initialized)
		return;
	this->m_device = (libusb_device_handle*)handle;
}

std::string ISNitro::getCachedSerial() {
	return this->cached_serial;
}

/**
 * Send a READ command.
 * @param cmd		[in] Command.
 * @param _slot		[in] Slot number for EMULATOR memory.
 * @param address	[in] Source address.
 * @param data		[out] Data.
 * @param len		[in] Length of data.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::sendReadCommand(uint16_t cmd, uint8_t _slot, uint32_t address, uint8_t *data, uint32_t len)
{
	NitroUSBCmd cdb;
	cdb.cmd = cpu_to_le16(cmd);
	cdb.op = NITRO_OP_READ;
	cdb._slot = _slot;
	cdb.address = cpu_to_le32(address);
	cdb.length = cpu_to_le32(len);
	cdb.zero = 0;

	// Send the READ command.
	int transferred = 0;
	int ret = libusb_bulk_transfer(m_device, BULK_EP_OUT,
		(uint8_t*)&cdb, (int)sizeof(cdb), &transferred, 1000);
	if (ret < 0) {
		return ret;
	}
	if (transferred != (int)sizeof(cdb)) {
		// Short write.
		return LIBUSB_ERROR_TIMEOUT;
	}

	// Read the data.
	ret = libusb_bulk_transfer(m_device, BULK_EP_IN,
		data, (int)len, &transferred, 1000);
	if (ret < 0) {
		return ret;
	}
	if (transferred != (int)len) {
		// Short read.
		return LIBUSB_ERROR_TIMEOUT;
	}

	return 0;
}

/**
 * Send a WRITE command.
 * @param cmd		[in] Command.
 * @param _slot		[in] Slot number for EMULATOR memory.
 * @param address	[in] Destination address.
 * @param data		[in] Data.
 * @param len		[in] Length of data.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::sendWriteCommand(uint16_t cmd, uint8_t _slot, uint32_t address, const uint8_t *data, uint32_t len)
{
	if (len == 0) {
		// No payload. Send the command buffer directly.
		NitroUSBCmd cdb;
		cdb.cmd = cpu_to_le16(cmd);
		cdb.op = NITRO_OP_WRITE;
		cdb._slot = _slot;
		cdb.address = cpu_to_le32(address);
		cdb.length = 0;
		cdb.zero = 0;

		int transferred = 0;
		int ret = libusb_bulk_transfer(m_device, BULK_EP_OUT,
			(uint8_t*)&cdb, (int)sizeof(cdb), &transferred, 1000);
		if (ret < 0)
			return ret;
		if (transferred != (int)sizeof(cdb)) {
			// Short write.
			return LIBUSB_ERROR_TIMEOUT;
		}
		return 0;
	}

	// NOTE: We need to include the command header before the payload,
	// so we'll send 8 KB chunks to avoid memory issues.
	static const uint32_t CHUNK_SIZE = 1048576U;
	unique_ptr<uint8_t[]> cdb_raw(new uint8_t[sizeof(NitroUSBCmd)+CHUNK_SIZE]);
	NitroUSBCmd *const pCdb = reinterpret_cast<NitroUSBCmd*>(cdb_raw.get());
	uint8_t *const pData = &cdb_raw[sizeof(NitroUSBCmd)];

	pCdb->cmd = cpu_to_le16(cmd);
	pCdb->op = NITRO_OP_WRITE;
	pCdb->_slot = _slot;
	pCdb->zero = 0;

	while (len > 0) {
		const uint32_t curlen = std::min(len, CHUNK_SIZE);
		const uint32_t txlen = curlen + sizeof(NitroUSBCmd);
		pCdb->address = cpu_to_le32(address);
		pCdb->length = cpu_to_le32(curlen);
		memcpy(pData, data, curlen);

		int transferred = 0;
		int ret = libusb_bulk_transfer(m_device, BULK_EP_OUT,
			cdb_raw.get(), (int)txlen, &transferred, 1000);
		if (ret < 0)
			return ret;
		if (transferred != (int)txlen) {
			// Short write.
			return LIBUSB_ERROR_TIMEOUT;
		}

		address += curlen;
		data += curlen;
		len -= curlen;
	}

	return 0;
}

/**
 * Reads the serial of the unit to the provided string.
 * @return 0 on success; libusb error code on error.
 */
// Adapted from MIT Code: https://github.com/Lorenzooone/cc3dsfs/blob/f6c0fffe4a2c7213e12a38e1d1824d75f5a1a358/source/CaptureDeviceSpecific/ISDevices/usb_is_device_communications.cpp#L758
// Which itself is from Gericom's documentation + MIT code
int ISNitro::getSerial(std::string* out_str)
{
	uint8_t buffer[IS_DEVICE_REAL_SERIAL_NUMBER_SIZE + 1];
	*out_str = "";

	int ret = sendReadCommand(NITRO_CMD_EMU_GET_SERIAL, 0, 0, buffer, IS_DEVICE_REAL_SERIAL_NUMBER_SIZE);

	if(ret < 0)
		return ret;

	buffer[IS_DEVICE_REAL_SERIAL_NUMBER_SIZE] = '\0';

	*out_str = std::string((char*)buffer);
	this->cached_serial = *out_str;

	return ret;
}

/**
 * Reads the capabilities of the unit to the provided out.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::getDeviceCapabilities(uint16_t* out) {
	static uint8_t buffer[0x2];
	int ret = readNECMemory(0x007FE080, buffer, 2);
	if(ret)
		return ret;
	*out = read_le16(buffer);
	return ret;
}

/**
 * Reads the RAM installed on the unit.
 * WARNING: Not all of it may be usable by the cartridge emulator...
 * Maybe there is a register that's not being set...
 * (By the official software as well...)
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::getDeviceInstalledRAM(uint32_t* out) {
	static uint8_t buffer[0x28];

	int ret = sendReadCommand(NITRO_CMD_GET_HARDWARE_INFORMATION, 0, 0, buffer, sizeof(buffer));
	if(ret)
		return ret;
	*out = read_le32(buffer + 4);
	return ret;
}

/**
 * Reset the entire IS-NITRO system.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::fullReset(void)
{
	// Turn off Slot 2 if it's enabled.
	// (Full Reset doesn't turn it off for some reason.)
	int ret = setSlotPower(2, false);
	if (ret < 0)
		return ret;

	static const uint8_t data[] = {NITRO_CMD_FULL_RESET, 0xF2};
	return sendWriteCommand(NITRO_CMD_FULL_RESET, 0, 0, data, sizeof(data));
}

/**
 * Set the RESET state of the Nintendo DS subsystem.
 *
 * Note that the LCDs will start to "fade" when in RESET.
 *
 * @param reset True to RESET; false to remove from RESET.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::ndsReset(bool reset)
{
	const uint8_t data[] = {NITRO_CMD_NDS_RESET, 0x00, reset, 0x00};
	return sendWriteCommand(NITRO_CMD_NDS_RESET, 0, 0, data, sizeof(data));
}

 /**
 * Set slot power.
 * @param _slot Slot number. (1 for DS, 2 for GBA)
 * @param on True to turn on; false to turn off.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::setSlotPower(uint8_t _slot, bool on)
{
	assert(_slot == 1 || _slot == 2);

	uint8_t data[] = {
		NITRO_CMD_MULTI_AD, 0x00, 0x00, 0x00,
		0 /* device */, 0x00, 0x00, 0x00,
		on,   0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00
	};

	int ret = 0;
	if (_slot == 1) {
		data[4] = 0x0A;	// slot 1
		ret = sendWriteCommand(NITRO_CMD_MULTI_AD, 0, 0, data, sizeof(data));
	} else /*if (_slot == 2)*/ {
		data[4] = 0x02;	// slot 2 (primary?)
		ret = sendWriteCommand(NITRO_CMD_MULTI_AD, 0, 0, data, sizeof(data));
		if (ret < 0)
			return ret;
		if (on) {
			data[4] = 0x04;	// slot 2 (secondary?)
			data[8] = 0;
			ret = sendWriteCommand(NITRO_CMD_MULTI_AD, 0, 0, data, sizeof(data));
		}
	}

	return ret;
}

/**
 * Set emulated chip ID.
 * @param _wanted_chip_id;	Wanted Chip ID.
 *							Note that different chips are read differently by the firmware.
 * @return 0 on success;	libusb error code on error.
 */
int ISNitro::setEmulatedChipID(uint32_t _wanted_chip_id)
{
	uint8_t data[] = {
		NITRO_CMD_MULTI_AD, 0x00, 0x00, 0x00,
		0x09, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00, 0x00, 0x00
	};
	write_le32(data + 8, _wanted_chip_id);

	return sendWriteCommand(NITRO_CMD_MULTI_AD, 0, 0, data, sizeof(data));
}

/**
 * Write to Slot-1 EMULATOR memory.
 *
 * NOTE: Caller should call this function in chunks itself for
 * better UI interactivity.
 *
 * @param _slot Emulated slot number. (1 for DS, 2 for GBA)
 * @param address Destination address.
 * @param data Data.
 * @param len Length of data.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::writeEmulationMemory(uint8_t _slot, uint32_t address, const uint8_t *data, uint32_t len)
{
	// NOTE: Must be a multiple of two bytes.
	assert(_slot == 1 || _slot == 2);
	assert(len % 2 == 0);
	return sendWriteCommand(NITRO_CMD_EMULATOR_MEMORY, _slot, address, data, len);
}

/**
 * Write to Slot-1 EMULATOR memory.
 *
 * NOTE: Caller should call this function in chunks itself for
 * better UI interactivity.
 *
 * @param _slot Emulated slot number. (1 for DS, 2 for GBA)
 * @param address Destination address.
 * @param data Data.
 * @param len Length of data.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::readEmulationMemory(uint8_t _slot, uint32_t address, uint8_t *data, uint32_t len) {
	// NOTE: Must be a multiple of two bytes.
	assert(_slot == 1 || _slot == 2);
	assert(len % 2 == 0);
	return sendReadCommand(NITRO_CMD_EMULATOR_MEMORY, _slot, address, data, len);
}

/**
 * Ejects/Inserts cartridge in the selected slot.
 *
 * @param slot1 Select the slot. (true for DS, false for GBA)
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::ejectSlot(bool slot1) {
	uint8_t cmd1[] = {0x01, 0x01};
	uint8_t cmd2[] = {0x00, 0x00};
	uint32_t address = 0xFC40032;
	if(!slot1) {
		cmd1[0] = 4;
		cmd1[1] = 0;
		address = 0xF841008;
	}
	int ret = writeNECMemory(address, cmd1, sizeof(cmd1));
	if(ret < 0)
		return ret;
	return writeNECMemory(address, cmd2, sizeof(cmd2));
}

/**
 * Enables/Disables slot 1 cartridge emulation.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::changeSlot1Emulation(bool enable)
{
	uint8_t cmd2[] = {0x01, 0x00};
	if(!enable)
		cmd2[0] = 0;
	return writeNECMemory(NITRO_NEC_REG_CARD_SLOT1_EMU, cmd2, sizeof(cmd2));
}

/**
 * Returns the debugger ROM's size.
 *
 * @return The size of the debugger ROM.
 */
size_t ISNitro::getDebuggerROMSize(void) {
	return sizeof(debugger_code);
}

/**
 * Stores the data of the region of memory that will be overwritten by the
 * debugger ROM.
 *
 * @param out_buf buffer the data is stored on.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::getPreDebuggerROMInstallData(uint8_t* out_buf) {
	return readEmulationMemory(1, 0xFF80000, out_buf, sizeof(debugger_code));
}

/**
 * Install the debugger ROM.
 * This is required in order to load an NDS game successfully.
 *
 * @param toFirmware If true, boot to NDS firmware instead of the game.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::installDebuggerROM(bool toFirmware)
{
	// Debugger ROM is installed at 0xFF80000 in EMULATOR memory.

	// ROM header and CONF section.
	uint8_t hdr[0x300];
	memcpy(hdr, debugger_code, sizeof(hdr));

	// Set the current RTC value.
	// TODO: Option to set the RTC?
	// RTC value is at 0x218
	// - Format (BCD): YY mm dd dw HH MM ss
	// - (dw == day of week; 2 == Tuesday)
#define DEC_TO_BCD(n) ((((n) / 10) << 4) | ((n) % 10))
	// TODO: localtime_r() if available.
	time_t now = time(nullptr);
	struct tm tm = *localtime(&now);
	// TODO: Validate fields.
	// FIXME: Only seems to work the first time the debugger ROM is loaded...
	hdr[0x218] = DEC_TO_BCD(tm.tm_year - 100);
	hdr[0x219] = DEC_TO_BCD(tm.tm_mon + 1);
	hdr[0x21A] = DEC_TO_BCD(tm.tm_mday);
	hdr[0x21B] = tm.tm_wday;
	hdr[0x21C] = DEC_TO_BCD(tm.tm_hour);
	hdr[0x21D] = DEC_TO_BCD(tm.tm_min);
	hdr[0x21E] = DEC_TO_BCD(tm.tm_sec);
	int ret = writeEmulationMemory(1, 0xFF80000, hdr, sizeof(hdr));
	if (ret < 0)
		return ret;

	// Write the rest of the debugger ROM.
	ret = writeEmulationMemory(1, 0xFF80000+sizeof(hdr),
		&debugger_code[sizeof(hdr)], sizeof(debugger_code)-sizeof(hdr));
	if (ret < 0)
		return ret;

	// Set the ISID in Slot 2.
	uint8_t isid[1024];
	memset(isid, 0, sizeof(isid));
	memset(isid, 0xFF, 0x90);
	memset(&isid[0xA0], 0xFF, 0x10);
	isid[0xF6] = 0xFF;
	isid[0xF7] = 0xFF;
	isid[0x100] = 'I';
	isid[0x101] = 'S';
	isid[0x102] = 'I';
	isid[0x103] = 'D';
	isid[0x104] = 1;
	ret = writeEmulationMemory(2, 0, isid, sizeof(isid));
	if (ret < 0)
		return ret;
	isid[0] = 0x7E;
	isid[1] = 0;
	ret = writeNECMemory(0x0F841000, isid, 2);
	if(ret < 0)
		return ret;

	// Overwrite the debugging pointers in the ROM header.
	const uint32_t debug_ptrs[4] = {
		cpu_to_le32(0x8FF80000), cpu_to_le32((uint32_t)sizeof(debugger_code)),
		cpu_to_le32(0x02700000), cpu_to_le32(0x02700004),
	};
	if (!toFirmware) {
		ret = writeEmulationMemory(1, 0x160, (const uint8_t*)debug_ptrs, sizeof(debug_ptrs));
	}
	return ret;
}

/**
 * Wait for the debugger ROM to initialize.
 * Debugger ROM must be installed and NDS must be out of reset.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::waitForDebuggerROM(void)
{
	uint8_t cmdSetCPU[] = {NITRO_CMD_SET_CPU, 0, 0, 0};

	// Try up to 1000 times.
	for (int i = 0; i < 1000; i++) {
		uint8_t bufARM9[8], bufARM7[8];

		// Set the current CPU to ARM9.
		cmdSetCPU[2] = NITRO_CPU_ARM9;
		int ret = sendWriteCommand(NITRO_CMD_SET_CPU, 0, 0, cmdSetCPU, sizeof(cmdSetCPU));
		if (ret < 0)
			return ret;

		// Read the debugger state. (cmd139?)
		ret = sendReadCommand(139, 0, 0, bufARM9, sizeof(bufARM9));
		if (ret < 0)
			return ret;

		// Set the current CPU to ARM7.
		cmdSetCPU[2] = NITRO_CPU_ARM7;
		ret = sendWriteCommand(NITRO_CMD_SET_CPU, 0, 0, cmdSetCPU, sizeof(cmdSetCPU));
		if (ret < 0)
			return ret;

		// Read the debugger state. (cmd139?)
		ret = sendReadCommand(139, 0, 0, bufARM7, sizeof(bufARM7));
		if (ret < 0)
			return ret;

		// Is the debugger initialized?
		if (bufARM9[3] == 1 && bufARM7[3] == 1) {
			// Debugger initialized!
			return 0;
		}

		// Wait 10ms and try again.
		usleep(10000);
	}

	// Debugger ROM failed to initialize...
	return LIBUSB_ERROR_TIMEOUT;
}

/**
 * Restores the region of memory overwritten by the
 * debugger ROM.
 *
 * @param stored_buf buffer the data was stored on.
 * @param toFirmware If true, boot to NDS firmware instead of the game.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::RemoveDebuggerROMInstallData(uint8_t* stored_buf, bool toFirmware) {
	// Overwrite the debugging pointers in the ROM header.
	if (!toFirmware) {
		const uint32_t debug_ptrs[4] = { 0, 0, 0, 0 };
		int ret = writeEmulationMemory(1, 0x160, (const uint8_t*)debug_ptrs, sizeof(debug_ptrs));
		if(ret < 0)
			return ret;
	}
	return writeEmulationMemory(1, 0xFF80000, stored_buf, sizeof(debugger_code));
}


#define READ_NEC_LIMIT 0x2000
/**
 * Read the NEC CPU's memory.
 *
 * @param address Destination address.
 * @param data Data.
 * @param len Length of data.
 * @return 0 on success; libusb error code on error.
 */
// Adapted from MIT Code: https://github.com/Lorenzooone/cc3dsfs/blob/f1e305c303800ed16a5e794332f4af29cdc7aa22/source/CaptureDeviceSpecific/ISDevices/usb_is_device_communications.cpp#L775
// Which itself is from Gericom's documentation + MIT code
int ISNitro::readNECMemory(uint32_t address, uint8_t *data, uint32_t len)
{
	// Payload must be a multiple of 2 bytes.
	assert(len % 2 == 0);
	for(uint32_t i = 0; i < (len + READ_NEC_LIMIT - 1) / READ_NEC_LIMIT; i++) {
		int inner_len = len - (READ_NEC_LIMIT * i);
		if(inner_len > READ_NEC_LIMIT)
			inner_len = READ_NEC_LIMIT;
		const uint32_t cdblen = sizeof(NitroNECCommand);
		unique_ptr<uint8_t[]> cdb(new uint8_t[cdblen]);
		NitroNECCommand *const pNecCmd = reinterpret_cast<NitroNECCommand*>(cdb.get());
		pNecCmd->cmd = NITRO_CMD_NEC_MEMORY_WRITE_READ_POS_NOINC;
		pNecCmd->unitSize = 2;
		pNecCmd->length = cpu_to_le16(inner_len / 2);
		pNecCmd->address = cpu_to_le32(address + (i * READ_NEC_LIMIT));
		int ret = sendWriteCommand(NITRO_CMD_NEC_MEMORY_WRITE_READ_POS_NOINC, 0, 0, cdb.get(), cdblen);
		if(ret)
			return ret;
		ret = sendReadCommand(NITRO_CMD_NEC_MEMORY_READ, 0, 0, data + (i * READ_NEC_LIMIT), inner_len);
		if(ret)
			return ret;
	}
	return 0;
}

/**
 * Write to the NEC CPU's memory.
 *
 * @param address Destination address.
 * @param data Data.
 * @param len Length of data.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::writeNECMemory(uint32_t address, const uint8_t *data, uint32_t len)
{
	// NEC commands have an 8-byte structure, followed by the payload.
	// Payload must be a multiple of 2 bytes.
	assert(len % 2 == 0);
	const uint32_t cdblen = len + sizeof(NitroNECCommand);
	unique_ptr<uint8_t[]> cdb(new uint8_t[cdblen]);
	NitroNECCommand *const pNecCmd = reinterpret_cast<NitroNECCommand*>(cdb.get());
	pNecCmd->cmd = NITRO_CMD_NEC_MEMORY_WRITE_NOINC;
	pNecCmd->unitSize = 2;
	pNecCmd->length = cpu_to_le16(len / 2);
	pNecCmd->address = cpu_to_le32(address);
	memcpy(&cdb[sizeof(NitroNECCommand)], data, len);
	return sendWriteCommand(NITRO_CMD_NEC_MEMORY_WRITE_NOINC, 0, 0, cdb.get(), cdblen);
}

/**
 * Unlock the AV functionality.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::unlockAV(void)
{
	static const uint8_t cmd1[] = {0x59, 0x00};
	int ret = writeNECMemory(NITRO_NEC_REG_VIDEO_UNLOCK0, cmd1, sizeof(cmd1));
	if (ret < 0)
		return ret;

	static const uint8_t cmd2[] = {0x4F, 0x00};
	ret = writeNECMemory(NITRO_NEC_REG_VIDEO_UNLOCK1, cmd2, sizeof(cmd2));
	if (ret < 0)
		return ret;

	static const uint8_t cmd3[] = {0x4B, 0x00};
	ret = writeNECMemory(NITRO_NEC_REG_VIDEO_UNLOCK2, cmd3, sizeof(cmd3));
	if (ret < 0)
		return ret;

	static const uint8_t cmd4[] = {0x4F, 0x00};
	ret = writeNECMemory(NITRO_NEC_REG_VIDEO_UNLOCK3, cmd4, sizeof(cmd4));
	return ret;
}

/**
 * Write a monitor configuration register.
 * @param reg Register number.
 * @param value Value.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::writeMonitorConfigRegister(uint8_t reg, uint16_t value)
{
	const uint8_t cmd1[] = {reg, 0};
	int ret = writeNECMemory(NITRO_NEC_REG_MONITOR_SEL, cmd1, sizeof(cmd1));
	if (ret < 0)
		return ret;

	const uint8_t cmd2[] = {(uint8_t)(value & 0xFF), 0};
	ret = writeNECMemory(NITRO_NEC_REG_MONITOR_DATA_LO, cmd2, sizeof(cmd2));
	if (ret < 0)
		return ret;

	const uint8_t cmd3[] = {(uint8_t)(value >> 8), 0};
	return writeNECMemory(NITRO_NEC_REG_MONITOR_DATA_HI, cmd3, sizeof(cmd3));
}

/**
 * Set the background color.
 * @param bg_color Background color. (ARGB32)
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::setBgColor(uint32_t bg_color)
{
	uint8_t cmd[] = {(uint8_t)(bg_color & 0xFF), 0x00};
	int ret = writeNECMemory(NITRO_NEC_REG_MONITOR_BG_B, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;
	bg_color >>= 8;
	cmd[0] = (uint8_t)(bg_color & 0xFF);
	ret = writeNECMemory(NITRO_NEC_REG_MONITOR_BG_G, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;
	bg_color >>= 8;
	cmd[0] = (uint8_t)(bg_color & 0xFF);
	return writeNECMemory(NITRO_NEC_REG_MONITOR_BG_R, cmd, sizeof(cmd));
}

/**
 * Set the AV mode settings.
 * @param mode AV mode.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::setAVModeSettings(const NitroAVModeSettings_t *mode)
{
	// TODO: Change interlaced to bitfields; add rotation.
	// Unlock the AV functionality.
	int ret = unlockAV();
	if (ret < 0)
		return ret;

	// AV1 monitor parameters
	ret = writeMonitorConfigRegister(0x80, (mode->av[0].aspect_ratio ? 192 : 225));
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x81, 352);
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x82, 44);
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x83, (44 - (mode->av[0].spacing / 2)));
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x84, mode->av[0].spacing);
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x85, !!mode->av[0].interlaced);
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x86, !!mode->av[0].aspect_ratio);
	if (ret < 0)
		return ret;

	// AV2 monitor parameters
	ret = writeMonitorConfigRegister(0x00, (mode->av[1].aspect_ratio ? 192 : 225));
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x01, 352);
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x02, 44);
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x03, (44 - (mode->av[1].spacing / 2)));
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x04, mode->av[1].spacing);
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x05, !!mode->av[1].interlaced);
	if (ret < 0)
		return ret;
	ret = writeMonitorConfigRegister(0x06, !!mode->av[1].aspect_ratio);
	if (ret < 0)
		return ret;

	// Set the background color.
	ret = setBgColor(mode->bg_color);
	if (ret < 0)
		return ret;

	// Monitor state bitfield.
	uint8_t monitor_state =  (uint8_t)mode->av[1].mode |
				((uint8_t)mode->rotation << 2) |
				((uint8_t)mode->av[0].mode << 4) |
				((uint8_t)mode->deflicker << 6);
	const uint8_t cmd[] = {monitor_state, 0};
	ret = writeNECMemory(NITRO_NEC_REG_MONITOR_STATE, cmd, sizeof(cmd));
	if (ret < 0)
		return ret;

	// Disable the cursor.
	// TODO: Separate into a separate function so we can make use of it later?
	// X,Y pos are set to 255 to hide the cursor.
	// FIXME: It doesn't completely hide it... (shows up at the top-right of the screen)
	uint8_t cmd_cursorPos[] = {0xFF, 0x00};
	ret = writeNECMemory(NITRO_NEC_REG_CURSOR_POS_X, cmd_cursorPos, sizeof(cmd_cursorPos));
	if (ret < 0)
		return ret;
	return writeNECMemory(NITRO_NEC_REG_CURSOR_POS_Y, cmd_cursorPos, sizeof(cmd_cursorPos));
}

/**
 * Locks (to on) or unlocks the state of the debug button.
 * When the state is locked, pressing the debug button on the controller
 * does nothing.
 * @param on Lock state.
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::updateDebugButtonState(bool on) {
	static uint8_t buffer[0x2];
	int ret = readNECMemory(0x08000000, buffer, 2);
	if(ret)
		return ret;
	if(on)
		buffer[0] |= 1;
	else
		buffer[0] &= ~1;
	return writeNECMemory(0x08000000, buffer, 2);
}

/**
 * Insert a breakpoint into a CPU to pause it.
 * CPU must be in BREAK in order to read from its memory space.
 * @param cpu CPU index. (See NitroCPU_e.)
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::breakProcessor(uint8_t cpu)
{
	// TODO: Split operations into separate functions?
	assert(cpu == 0 || cpu == 1);

	// Set the current CPU.
	const uint8_t cmdSetCPU[] = {NITRO_CMD_SET_CPU, 0, cpu, 0};
	int ret = sendWriteCommand(NITRO_CMD_SET_CPU, 0, 0, cmdSetCPU, sizeof(cmdSetCPU));
	if (ret < 0)
		return ret;

	// Toggle the FIQ pin for the CPU.
	ret = sendWriteCommand(NITRO_CMD_SET_FIQ_PIN, 0, 1, nullptr, 0);
	if (ret < 0)
		return ret;
	ret = sendWriteCommand(NITRO_CMD_SET_FIQ_PIN, 0, 0, nullptr, 0);
	if (ret < 0)
		return ret;

	// Send command A0. (What does it do?)
	const uint8_t cmd160[] = {160, cpu};
	ret = sendWriteCommand(160, 0, 0, cmd160, sizeof(cmd160));
	if (ret < 0)
		return ret;

	// Set breakpoints.
	// TODO: Breakpoint builder.
	// 8 == begin break
	const uint32_t cmdBkpt[] = {cpu_to_le32(NITRO_CMD_SET_BREAKPOINTS), cpu_to_le32(4), cpu_to_le32(8)};
	ret = sendWriteCommand(NITRO_CMD_SET_BREAKPOINTS, 0, 0, (const uint8_t*)cmdBkpt, sizeof(cmdBkpt));
	if (ret < 0)
		return ret;

	return ret;
}

/**
 * Continue the CPU from break.
 * @param cpu CPU index. (See NitroCPU_e.)
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::continueProcessor(uint8_t cpu)
{
	// TODO: Split operations into separate functions?
	assert(cpu == 0 || cpu == 1);

	// Set the current CPU.
	const uint8_t cmdSetCPU[] = {NITRO_CMD_SET_CPU, 0, cpu, 0};
	int ret = sendWriteCommand(NITRO_CMD_SET_CPU, 0, 0, cmdSetCPU, sizeof(cmdSetCPU));
	if (ret < 0)
		return ret;

	// cmd 135?
	static const uint8_t cmd135[] = {135, 0, 2, 0,    0,0,0,0, 0,0,0,0};
	ret = sendWriteCommand(135, 0, 0, cmd135, sizeof(cmd135));
	if (ret < 0)
		return ret;

	// Set breakpoints.
	// TODO: Breakpoint builder.
	// 9 == continue from break
	const uint32_t cmdBkpt[] = {cpu_to_le32(NITRO_CMD_SET_BREAKPOINTS), cpu_to_le32(4), cpu_to_le32(9)};
	ret = sendWriteCommand(NITRO_CMD_SET_BREAKPOINTS, 0, 0, (const uint8_t*)cmdBkpt, sizeof(cmdBkpt));
	if (ret < 0)
		return ret;

	// cmd 133?
	static const uint8_t cmd133[] = {133, 0};
	ret = sendWriteCommand(133, 0, 0, cmd133, sizeof(cmd133));
	if (ret < 0)
		return ret;

	return ret;
}

/**
 * Send cmd174 to the specified CPU.
 * This is usually done after initializing the debugger ROM.
 * @param cpu CPU index. (See NitroCPU_e.)
 * @return 0 on success; libusb error code on error.
 */
int ISNitro::sendCpuCMD174(uint8_t cpu)
{
	// TODO: Split operations into separate functions?
	assert(cpu == 0 || cpu == 1);

	// Set the current CPU.
	const uint8_t cmdSetCPU[] = {NITRO_CMD_SET_CPU, 0, cpu, 0};
	int ret = sendWriteCommand(NITRO_CMD_SET_CPU, 0, 0, cmdSetCPU, sizeof(cmdSetCPU));
	if (ret < 0)
		return ret;

	// Send cmd174.
	const uint32_t cmd174[] = {cpu_to_le32(174), cpu_to_le32(3), cpu_to_le32(1), 0, 0};
	return sendWriteCommand(174, 0, 0, (const uint8_t*)cmd174, sizeof(cmd174));
}
