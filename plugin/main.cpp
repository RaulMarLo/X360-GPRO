// Loads the probe on the console: kernel addresses, hooks and the port scan.
// Addresses and ordinals are the ones hiddriver360 and hidforge360 use on
// kernel 17559. The code bytes are compared first, so on any other kernel, or
// with another HID plugin loaded, this plugin only writes that to its log.
#include "probe.h"
#include "Detours.h"

static const DWORD ADD_DEVICE = 0x800E4D68;
static const DWORD REMOVE_DEVICE = 0x800E4D28;
static const DWORD GET_INTERFACE = 0x800D8500;

static Detour g_addDetour;
static Detour g_removeDetour;

struct CodeWord {
	DWORD value;
	DWORD mask;
};

static const CodeWord kAdd[] = { { 0x7D8802A6, 0xFFFFFFFF }, { 0, 0 }, { 0x94210000, 0xFFFF0000 }, { 0x7C7B1B78, 0xFFFFFFFF } };
static const CodeWord kRemove[] = { { 0x81630000, 0xFFFF0000 }, { 0x39400000, 0xFFFF0000 }, { 0x39200000, 0xFFFF0000 }, { 0x994B0000, 0xFFFF0000 } };
static const CodeWord kInterface[] = { { 0x89430000, 0xFFFF0000 }, { 0x3D600000, 0xFFFF0000 }, { 0x396B0000, 0xFFFF0000 }, { 0x554AFF3A, 0xFFFFFFFF } };

static bool CodeMatches(const char* name, DWORD address, const CodeWord* expected) {
	if (!ShimAddressValid((const void*)address)) {
		LOG("%s at %08x is not mapped\n", name, address);
		return false;
	}
	const DWORD* code = (const DWORD*)address;
	DWORD diff = 0;
	for (int i = 0; i < 4; i++)
		diff |= (code[i] ^ expected[i].value) & expected[i].mask;
	LOG("%s at %08x: %08x %08x %08x %08x %s\n", name, address, code[0], code[1], code[2], code[3],
		diff ? "NOT as expected" : "ok");
	return diff == 0;
}

static int AddDeviceHook(UsbNode* node) {
	int result = 0;
	if (ProbeAddDevice(node, &result))
		return result;
	return g_addDetour.GetOriginal<int (*)(UsbNode*)>()(node);
}

static int RemoveDeviceHook(UsbNode* node) {
	if (ProbeRemoveDevice(node))
		return 0;
	return g_removeDetour.GetOriginal<int (*)(UsbNode*)>()(node);
}

// ---------------------------------------------------------------------------
// Read-only port scan. A wheel in a console-only mode may never reach the HID
// driver; this still shows that something sits on the port. From hidforge360,
// without its port reset.
// ---------------------------------------------------------------------------

typedef void (*DpcRoutine)(void*, void*, void*, void*);
typedef NTSTATUS (*CallDpc)(DpcRoutine, void*, DWORD, void*, void*);
typedef BYTE* (*RootNode)(DWORD);
typedef BYTE* (*PortNode)(BYTE*, DWORD);

static RootNode g_rootNode;
static PortNode g_portNode;

struct PortRecord {
	BYTE valid;
	BYTE bytes[16];
};

static PortRecord g_ports[32];
static PortRecord g_lastPorts[32];

static const DWORD kCall[1] = { 0x7D8802A6 };
static const DWORD kRoot[2] = { 0x3D60801B, 0x546A103A };
static const DWORD kPort[2] = { 0x89230008, 0x3D40801B };

static __attribute__((noinline)) bool NodeReadable(const BYTE* p) {
	if (!p)
		return false;
	int first = ShimAddressValid(p);
	int last = ShimAddressValid(p + 15);
	return (first & last) != 0;
}

static void ScanDpc(void*, void*, void*, void*) {
	for (DWORD c = 0; c < 4; c++) {
		BYTE* root = g_rootNode(c);
		if (!NodeReadable(root) || (root[8] & 3) != c)
			continue;
		for (DWORD p = 0; p < 8; p++) {
			BYTE* node = g_portNode(root, p);
			if (!NodeReadable(node))
				continue;
			g_ports[c * 8 + p].valid = 1;
			memcpy(g_ports[c * 8 + p].bytes, node, 16);
		}
	}
}

static void ScanThread(PVOID) {
	void* kernel = ShimModuleHandle("xboxkrnl.exe");
	void *call = NULL, *root = NULL, *port = NULL;
	if (!kernel || !ShimGetProc(kernel, 886, &call) || !ShimGetProc(kernel, 880, &root) || !ShimGetProc(kernel, 881, &port)) {
		LOG("port scan: functions not found\n");
		return;
	}
	const DWORD *a = (const DWORD*)call, *b = (const DWORD*)root, *c = (const DWORD*)port;
	if (!ShimAddressValid(a) || !ShimAddressValid(b) || !ShimAddressValid(c) || a[0] != kCall[0] || b[0] != kRoot[0] ||
		b[1] != kRoot[1] || c[0] != kPort[0] || c[1] != kPort[1]) {
		LOG("port scan: kernel code not as expected, scan skipped\n");
		return;
	}
	g_rootNode = (RootNode)root;
	g_portNode = (PortNode)port;
	LOG("port scan: running for 10 minutes\n");
	for (int pass = 0; pass < 600; pass++) {
		ShimSleep(1000);
		memset(g_ports, 0, sizeof(g_ports));
		NTSTATUS status = ((CallDpc)call)(ScanDpc, NULL, 2, NULL, NULL);
		if (NT_ERROR(status)) {
			LOG("port scan: stopped, status %08x\n", (DWORD)status);
			return;
		}
		for (DWORD i = 0; i < 32; i++) {
			if (!memcmp(&g_ports[i], &g_lastPorts[i], sizeof(PortRecord)))
				continue;
			const DWORD* w = (const DWORD*)g_ports[i].bytes;
			if (g_ports[i].valid) {
				DWORD words[4];
				memcpy(words, w, 16);
				LOG("port scan: controller %u port %u: %08x %08x %08x %08x\n", i / 8, i % 8, words[0], words[1], words[2], words[3]);
			}
			else {
				LOG("port scan: controller %u port %u empty\n", i / 8, i % 8);
			}
			memcpy(&g_lastPorts[i], &g_ports[i], sizeof(PortRecord));
		}
	}
	LOG("port scan: finished\n");
}

static bool ResolveUsb() {
	void* kernel = ShimModuleHandle("xboxkrnl.exe");
	if (!kernel)
		return false;
	int found = 0;
	found += ShimGetProc(kernel, 759, &g_usb.getDeviceDescriptor);
	found += ShimGetProc(kernel, 744, &g_usb.getEndpointDescriptor);
	found += ShimGetProc(kernel, 740, &g_usb.addDeviceComplete);
	found += ShimGetProc(kernel, 746, &g_usb.openDefaultEndpoint);
	found += ShimGetProc(kernel, 747, &g_usb.openEndpoint);
	found += ShimGetProc(kernel, 742, &g_usb.getDeviceSpeed);
	found += ShimGetProc(kernel, 748, &g_usb.queueTransfer);
	g_usb.getInterfaceDescriptor = (const BYTE* (*)(UsbNode*))GET_INTERFACE;
	return found == 7;
}

extern "C" BOOL DllMain(HANDLE Handle, DWORD Reason, PVOID Reserved) {
	if (Reason != 1) // DLL_PROCESS_ATTACH
		return TRUE;
	// Way out if anything goes wrong: start the console with the tray open.
	if (ShimTrayOpen())
		return FALSE;

	// From here on the log thread runs in this module, so it must stay loaded.
	if (!ShimStartLog())
		return FALSE;
	LOG("wheelprobe 2 with motor test, kernel %u, module %p\n", ShimKernelBuild(), Handle);
	if (ShimKernelBuild() != 17559) {
		LOG("only kernel 17559 is supported: nothing hooked\n");
		return TRUE;
	}
	int ok = 0;
	ok += CodeMatches("HidAddDevice", ADD_DEVICE, kAdd);
	ok += CodeMatches("HidRemoveDevice", REMOVE_DEVICE, kRemove);
	ok += CodeMatches("UsbdGetInterfaceDescriptor", GET_INTERFACE, kInterface);
	if (ok != 3) {
		LOG("nothing hooked: remove other USB controller plugins and try again\n");
		return TRUE;
	}
	if (!ResolveUsb()) {
		LOG("USB functions not found: nothing hooked\n");
		return TRUE;
	}
	g_addDetour = Detour((void*)ADD_DEVICE, (const void*)AddDeviceHook);
	g_removeDetour = Detour((void*)REMOVE_DEVICE, (const void*)RemoveDeviceHook);
	g_removeDetour.Install();
	g_addDetour.Install();
	LOG("ready: plug the wheel in now\n");
	ShimStartThread(ScanThread, 0x8000);
	return TRUE;
}
