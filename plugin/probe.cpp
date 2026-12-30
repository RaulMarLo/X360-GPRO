// Wheel probe: records how a Logitech wheel looks to the Xbox 360.
//
// It opens the wheel's interfaces, reads their descriptors and input reports,
// and opens the motor endpoint. Nothing in this file sends to that endpoint;
// only motor.cpp does, while A is held on the wheel. No SET request is ever
// sent, so no setting of the wheel is changed.
//
// Rules inherited from hidforge360, learned on real consoles: no allocation in
// the USB callbacks, transfer blocks never move, nothing of ours at TRB + 0x1C.
#include "probe.h"
#include "motor.h"

UsbApi g_usb;

static const int USB_TYPE_INTERRUPT = 3;
static const int USB_OUT = 0;
static const int USB_IN = 1;

static const DWORD SLOT_COUNT = 12;       // a wheel uses up to 3 per plug-in
static const DWORD REPORT_SIZE = 512;
static const DWORD DESCRIPTOR_SIZE = 1024;
static const DWORD MAX_ERRORS = 20;

// What the kernel expects behind UsbNode::driver for a HID device.
struct HidExtension {
	UsbNode* node;        // 00
	UsbTrb in;            // 04
	DWORD inBytes;        // 20, written by the stack
	UsbTrb control;       // 24
	DWORD controlBytes;   // 40, written by the stack
	BYTE setup[8];        // 44
	BYTE gap4C[4];
	DWORD cleanupHandler; // 50
	BYTE gap54[24];
	DWORD queue;          // 6C
	BYTE alwaysOne;       // 70
	BYTE alwaysOneTwo;
	BYTE unknownFlag;
	BYTE alwaysZero;
	BYTE cleanedUp;       // 74
	BYTE byte75;
	BYTE alwaysZeroTwo;
	BYTE deviceType;
	BYTE alwaysZeroThree;
	BYTE alwaysZeroFour;
};

struct OutBlock {
	UsbTrb trb;
	DWORD bytes;
};

#ifndef WP_HOST_TEST
static_assert(sizeof(UsbTrb) == 0x1C, "transfer block size");
static_assert(__builtin_offsetof(HidExtension, inBytes) == 0x20, "input byte count");
static_assert(__builtin_offsetof(HidExtension, control) == 0x24, "control transfer block");
static_assert(__builtin_offsetof(HidExtension, setup) == 0x44, "setup packet");
static_assert(__builtin_offsetof(HidExtension, cleanupHandler) == 0x50, "cleanup handler");
static_assert(__builtin_offsetof(HidExtension, queue) == 0x6C, "queue");
static_assert(__builtin_offsetof(HidExtension, cleanedUp) == 0x74, "cleaned up flag");
static_assert(__builtin_offsetof(HidExtension, deviceType) == 0x77, "device type");
#endif

struct Slot {
	UsbNode* node;       // null after removal; the slot itself is never reused
	BYTE used;
	BYTE interfaceNumber;
	BYTE inOpen;
	BYTE wantsDescriptor;
	WORD descriptorLength;
	DWORD errors;
	DWORD reports;
	DWORD lines;
	DWORD lastLine;
	DWORD lastLength;
	BYTE last[64];
	WORD product;
	BYTE paddles;        // bit 0 right, bit 1 left
	DWORD rightPresses;
	DWORD leftPresses;
};

// Aligned so that no transfer block or buffer crosses a page.
static HidExtension g_ext[SLOT_COUNT] __attribute__((aligned(256)));
static OutBlock g_out[SLOT_COUNT] __attribute__((aligned(256)));
static BYTE g_report[SLOT_COUNT][REPORT_SIZE] __attribute__((aligned(4096)));
static BYTE g_outReport[SLOT_COUNT][64] __attribute__((aligned(256)));
static BYTE g_descriptor[SLOT_COUNT][DESCRIPTOR_SIZE] __attribute__((aligned(4096)));
static Slot g_slots[SLOT_COUNT];
static volatile LONG g_controlBusy;

struct WheelId {
	WORD product;
	const char* name;
};

static const WheelId kWheels[] = {
	{ 0xC24F, "G29" },
	{ 0xC262, "G920" },
	{ 0xC266, "G923 PlayStation, PC mode" },
	{ 0xC267, "G923 PlayStation, console mode" },
	{ 0xC268, "G PRO" },
	{ 0xC269, "G PRO, PS5 mode" },
	{ 0xC26D, "G923 Xbox, console mode" },
	{ 0xC26E, "G923 Xbox, PC mode" },
	{ 0xC272, "G PRO or RS50 in compatibility mode" },
	{ 0xC275, "RS50 Xbox, console mode" },
	{ 0xC276, "RS50" },
};

// Descriptors are little-endian, so they are always read byte by byte.
static WORD Le16(const BYTE* p) {
	return (WORD)(p[0] | (p[1] << 8));
}

static bool Readable(const BYTE* p, DWORD length) {
	if (!p)
		return false;
	int first = ShimAddressValid(p);
	int last = ShimAddressValid(p + length - 1);
	return (first & last) != 0;
}

static void LogHex(const char* what, DWORD slot, const BYTE* p, DWORD length) {
	static const char digits[] = "0123456789abcdef";
	for (DWORD offset = 0; offset < length; offset += 32) {
		char text[32 * 3 + 1];
		DWORD n = 0;
		for (DWORD i = offset; i < length && i < offset + 32; i++) {
			text[n++] = digits[p[i] >> 4];
			text[n++] = digits[p[i] & 15];
			text[n++] = ' ';
		}
		text[n] = 0;
		LOG("%s slot %u +%03x: %s\n", what, slot, offset, text);
	}
}

static void StartNextDescriptor();

static int DescriptorComplete(void* trb, int status) {
	HidExtension* ext = (HidExtension*)((BYTE*)trb - __builtin_offsetof(HidExtension, control));
	DWORD slot = (DWORD)(ext - g_ext);
	if (slot < SLOT_COUNT) {
		DWORD length = ext->controlBytes;
		LOG("report descriptor slot %u: status %08x, %u of %u bytes\n", slot, (DWORD)status, length,
			(DWORD)g_slots[slot].descriptorLength);
		if (length > g_slots[slot].descriptorLength)
			length = g_slots[slot].descriptorLength;
		if (status == 0)
			LogHex("rdesc", slot, g_descriptor[slot], length);
	}
	InterlockedExchange(&g_controlBusy, 0);
	StartNextDescriptor();
	return 0;
}

// One control request at a time: the interfaces of a wheel share endpoint 0.
static void StartNextDescriptor() {
	if (InterlockedExchange(&g_controlBusy, 1))
		return;
	for (DWORD i = 0; i < SLOT_COUNT; i++) {
		Slot* s = &g_slots[i];
		if (!s->wantsDescriptor || !s->node)
			continue;
		s->wantsDescriptor = 0;
		HidExtension* ext = &g_ext[i];
		// GET_DESCRIPTOR, HID report descriptor: a read, it changes nothing.
		ext->setup[0] = 0x81;
		ext->setup[1] = 0x06;
		ext->setup[2] = 0x00;
		ext->setup[3] = 0x22;
		ext->setup[4] = s->interfaceNumber;
		ext->setup[5] = 0;
		ext->setup[6] = (BYTE)s->descriptorLength;
		ext->setup[7] = (BYTE)(s->descriptorLength >> 8);
		ext->controlBytes = 0;
		ext->control.buffer = g_descriptor[i];
		ext->control.length = s->descriptorLength;
		ext->control.flags = 1;
		ext->control.callback = (void*)DescriptorComplete;
		ext->control.savedEndpoint = ext->control.endpoint;
		// The result is a token, not a status; the callback carries the status.
		g_usb.queueTransfer(s->node, &ext->control);
		return;
	}
	InterlockedExchange(&g_controlBusy, 0);
}

static void LogReport(DWORD slot, const BYTE* data, DWORD length) {
	Slot* s = &g_slots[slot];
	if (length > sizeof(s->last))
		length = sizeof(s->last);
	s->reports++;

	bool first = s->reports == 1 || length != s->lastLength;
	bool buttons = false, any = false;
	for (DWORD i = 0; i < length; i++) {
		if (data[i] != s->last[i]) {
			any = true;
			if (i < 4)
				buttons = true;
		}
	}
	if (!first && !any)
		return;

	// The first bytes hold the buttons on these wheels: log every change, and
	// axis movement four times a second.
	DWORD now = GetTickCount();
	DWORD wait = buttons ? 0 : 250;
	if (!first && (DWORD)(now - s->lastLine) < wait)
		return;
	// Interface 0 is the joystick; the others must not fill the log.
	DWORD limit = s->interfaceNumber == 0 ? 350 : 60;
	if (s->lines >= limit)
		return;
	s->lines++;
	s->lastLine = now;
	s->lastLength = length;
	memcpy(s->last, data, length);
	LogHex("input", slot, data, length);
	if (s->lines == limit)
		LOG("input slot %u: line limit reached\n", slot);
}

static bool IsPro(WORD product) {
	return product == 0xC272 || product == 0xC268;
}

// Counts every paddle pull, whatever the log limits do.
static void WatchPaddles(DWORD slot, const BYTE* data, DWORD length) {
	Slot* s = &g_slots[slot];
	if (s->interfaceNumber != 0 || length < 11)
		return;
	// PRO mode has no report id, G923 mode has one: buttons 5 and 6 (right and
	// left paddle) are the lowest bits of the second button byte.
	BYTE now = (length >= 30 ? data[1] : data[2]) & 3;
	BYTE pressed = now & ~s->paddles;
	s->paddles = now;
	if (pressed & 1) {
		s->rightPresses++;
		if (s->rightPresses <= 20)
			LOG("paddle: RIGHT pull %u\n", s->rightPresses);
	}
	if (pressed & 2) {
		s->leftPresses++;
		if (s->leftPresses <= 20)
			LOG("paddle: LEFT pull %u\n", s->leftPresses);
	}
}

static int InputComplete(void* trb, int status) {
	HidExtension* ext = (HidExtension*)((BYTE*)trb - __builtin_offsetof(HidExtension, in));
	DWORD slot = (DWORD)(ext - g_ext);
	if (slot >= SLOT_COUNT)
		return 0;
	Slot* s = &g_slots[slot];
	if (!s->node || ext->cleanedUp)
		return 0;

	bool joystick = s->interfaceNumber == 0 && IsPro(s->product);
	if (status != 0) {
		if (joystick)
			MotorAbort("input failed");
		s->errors++;
		if (s->errors <= 3)
			LOG("input slot %u: transfer status %08x\n", slot, (DWORD)status);
		if (s->errors >= MAX_ERRORS) {
			LOG("input slot %u: stopped after %u errors\n", slot, s->errors);
			return 0;
		}
	}
	else {
		s->errors = 0;
		DWORD length = ext->inBytes;
		if (length > ext->in.length)
			length = ext->in.length;
		if (length) {
			WatchPaddles(slot, g_report[slot], length);
			if (joystick)
				MotorInput(g_report[slot], length);
			LogReport(slot, g_report[slot], length);
		}
	}
	return g_usb.queueTransfer(s->node, &ext->in);
}

// Logs what follows the interface descriptor (HID and endpoint descriptors) and
// returns the length of the HID report descriptor, or 0.
static WORD LogInterface(const BYTE* itf) {
	WORD reportLength = 0;
	const BYTE* p = itf;
	DWORD total = 0;
	for (int i = 0; i < 8; i++) {
		if (!Readable(p, 2))
			break;
		BYTE length = p[0], type = p[1];
		if (length < 2 || length > 64 || total + length > 128 || !Readable(p, length))
			break;
		// Another interface or a new configuration starts here.
		if (i && (type == 1 || type == 2 || type == 4 || type == 11))
			break;
		LogHex(type == 4 ? "  interface" : type == 5 ? "  endpoint" : type == 0x21 ? "  hid" : "  other", 0, p, length);
		if (type == 0x21 && length >= 9 && p[6] == 0x22 && !reportLength)
			reportLength = Le16(p + 7);
		p += length;
		total += length;
	}
	return reportLength;
}

static const char* WheelName(WORD vendor, WORD product) {
	if (vendor != 0x046D)
		return NULL;
	for (DWORD i = 0; i < sizeof(kWheels) / sizeof(kWheels[0]); i++)
		if (kWheels[i].product == product)
			return kWheels[i].name;
	return NULL;
}

bool ProbeAddDevice(UsbNode* node, int* result) {
	const BYTE* device = g_usb.getDeviceDescriptor(node);
	const BYTE* itf = g_usb.getInterfaceDescriptor(node);
	if (!Readable(device, 18) || !Readable(itf, 9)) {
		LOG("HID add: node %p has no readable descriptors\n", node);
		return false;
	}
	WORD vendor = Le16(device + 8), product = Le16(device + 10);
	const char* name = WheelName(vendor, product);
	LOG("HID add: node %p, %04x:%04x (%s), interface %u of class %02x/%02x/%02x, speed %d\n", node, (DWORD)vendor,
		(DWORD)product, name ? name : "not a known wheel", (DWORD)itf[2], (DWORD)itf[5], (DWORD)itf[6], (DWORD)itf[7],
		g_usb.getDeviceSpeed(node));
	if (vendor != 0x046D)
		return false;

	LogHex("  node", 0, (const BYTE*)node, Readable((const BYTE*)node, 16) ? 16 : 0);
	LogHex("  device", 0, device, 18);
	WORD reportLength = LogInterface(itf);
	if (!name || itf[5] != 3)
		return false;

	DWORD slot = 0;
	while (slot < SLOT_COUNT && g_slots[slot].used)
		slot++;
	if (slot == SLOT_COUNT) {
		LOG("no free slot left: restart the console to test again\n");
		return false;
	}

	Slot* s = &g_slots[slot];
	HidExtension* ext = &g_ext[slot];
	s->used = 1;
	s->interfaceNumber = itf[2];
	s->product = product;
	LOG("slot %u = interface %u\n", slot, (DWORD)itf[2]);

	// Same field values as hiddriver360, whose devices the kernel accepts.
	ext->node = node;
	ext->alwaysOne = 1;
	ext->alwaysOneTwo = 1;
	ext->byte75 = 1;
	ext->in.flags = 1;
	node->driver = ext;
	s->node = node;

	g_usb.addDeviceComplete(node, 0);

	*result = g_usb.openDefaultEndpoint(node, &ext->control);
	LOG("slot %u control endpoint: open status %08x\n", slot, (DWORD)*result);
	if (NT_ERROR(*result))
		return true;

	const BYTE* out = g_usb.getEndpointDescriptor(node, 0, USB_TYPE_INTERRUPT, USB_OUT);
	if (Readable(out, 7)) {
		int status = g_usb.openEndpoint(node, USB_TYPE_INTERRUPT, out[2], Le16(out + 4) & 0x7FF, out[6], &g_out[slot].trb);
		LOG("slot %u OUTPUT endpoint %02x (packet %u, interval %u): open status %08x%s\n", slot, (DWORD)out[2],
			(DWORD)(Le16(out + 4) & 0x7FF), (DWORD)out[6], (DWORD)status, NT_ERROR(status) ? " FAILED" : " OK");
		if (!NT_ERROR(status) && itf[2] == 2 && (Le16(out + 4) & 0x7FF) == 64) {
			if (IsPro(product))
				MotorAttach(node, &g_out[slot].trb, g_outReport[slot]);
			else
				LOG("motor: test only runs in PRO mode, not with this id\n");
		}
	}
	else {
		LOG("slot %u: no output endpoint\n", slot);
	}

	const BYTE* in = g_usb.getEndpointDescriptor(node, 0, USB_TYPE_INTERRUPT, USB_IN);
	if (Readable(in, 7)) {
		DWORD packet = Le16(in + 4) & 0x7FF;
		if (packet == 0 || packet > REPORT_SIZE) {
			LOG("slot %u: input packet size %u not supported\n", slot, packet);
		}
		else {
			int status = g_usb.openEndpoint(node, USB_TYPE_INTERRUPT, in[2], packet, in[6], &ext->in);
			LOG("slot %u input endpoint %02x (packet %u, interval %u): open status %08x\n", slot, (DWORD)in[2], packet,
				(DWORD)in[6], (DWORD)status);
			if (!NT_ERROR(status)) {
				ext->in.callback = (void*)InputComplete;
				ext->in.savedEndpoint = ext->in.endpoint;
				ext->in.buffer = g_report[slot];
				ext->in.length = packet;
				s->inOpen = 1;
			}
		}
	}
	else {
		LOG("slot %u: no input endpoint\n", slot);
	}

	if (reportLength) {
		s->descriptorLength = reportLength > DESCRIPTOR_SIZE ? (WORD)DESCRIPTOR_SIZE : reportLength;
		s->wantsDescriptor = 1;
		StartNextDescriptor();
	}

	*result = 0;
	if (s->inOpen)
		*result = g_usb.queueTransfer(node, &ext->in);
	return true;
}

bool ProbeRemoveDevice(UsbNode* node) {
	for (DWORD i = 0; i < SLOT_COUNT; i++) {
		if (g_slots[i].node != node)
			continue;
		if (g_slots[i].interfaceNumber == 0) {
			MotorAbort("unplugged");
			LOG("paddle: total RIGHT %u, LEFT %u\n", g_slots[i].rightPresses, g_slots[i].leftPresses);
		}
		MotorDetach(node);
		LOG("slot %u removed after %u reports\n", i, g_slots[i].reports);
		// As hiddriver360 does: mark it and let go. The slot is not reused, so
		// a late callback can never reach a transfer block in use by another.
		g_ext[i].cleanedUp = 1;
		g_slots[i].node = NULL;
		g_slots[i].wantsDescriptor = 0;
		node->driver = NULL;
		return true;
	}
	return false;
}
