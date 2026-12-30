// The probe itself. It has no kernel addresses in it, so tests/ can run it on a
// PC against a fake USB stack.
#pragma once

#ifdef WP_HOST_TEST
#include "host.h"
#else
#include "shim.h"
#endif

// One interface of a USB device, as the kernel hands it to a class driver.
struct UsbNode {
	void* driver;
};

// Transfer block of the 360's USB stack. The stack writes the number of bytes
// it moved right behind it, so that word must stay free.
struct UsbTrb {
	void* endpoint;
	void* callback;
	void* savedEndpoint;
	BYTE padding[4];
	BYTE flags;
	BYTE controllerIndex;
	BYTE pad2;
	BYTE endpointIndex;
	void* buffer;
	DWORD length;
};

typedef int (*UsbCallback)(void* trb, int status);

struct UsbApi {
	const BYTE* (*getDeviceDescriptor)(UsbNode*);
	const BYTE* (*getInterfaceDescriptor)(UsbNode*);
	const BYTE* (*getEndpointDescriptor)(UsbNode*, int index, int type, int direction);
	int (*getDeviceSpeed)(UsbNode*);
	int (*addDeviceComplete)(UsbNode*, int status);
	int (*openDefaultEndpoint)(UsbNode*, void* trb);
	int (*openEndpoint)(UsbNode*, int type, int address, int packet, int interval, void* trb);
	int (*queueTransfer)(UsbNode*, void* trb);
};

extern UsbApi g_usb;

// Returns true when the probe took the interface; *result is then what the hook
// must return. Returns false when the original driver should see it.
bool ProbeAddDevice(UsbNode* node, int* result);
// Returns true when the interface was one of ours.
bool ProbeRemoveDevice(UsbNode* node);
