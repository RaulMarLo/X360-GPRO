// Runs the probe against a fake USB stack with an RS50-shaped wheel.
// The interface layout is the RS50's, documented by logitech-trueforce-linux-driver.
#include "../plugin/probe.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <map>
#include <string>
#include <vector>

static std::string g_logText;
static DWORD g_now = 1000;
void hid_log(const char* f, ...) {
	char b[512]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a); g_logText += b;
}
DWORD GetTickCount() { return g_now; }
int ShimAddressValid(const void* p) { return p != nullptr; }

#define CHECK(x) do { if (!(x)) { printf("%s", g_logText.c_str()); printf("FAILED line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

struct FakeNode { UsbNode node; BYTE rest[24]; std::vector<BYTE> device, itf; const BYTE *in, *out; };
struct Pending { UsbNode* node; UsbTrb* trb; };
static std::vector<Pending> g_pending;
static std::map<void*, int> g_endpointAddress;   // endpoint handle -> address
static int g_outTransfers, g_setRequests, g_controlInFlight, g_maxControl, g_failOut, g_failControl;
static uintptr_t g_nextHandle = 0x1000;

static FakeNode* F(UsbNode* n) { return (FakeNode*)n; }
static const BYTE* DevDesc(UsbNode* n) { return F(n)->device.data(); }
static const BYTE* ItfDesc(UsbNode* n) { return F(n)->itf.data(); }
static const BYTE* EpDesc(UsbNode* n, int i, int, int dir) { return i ? nullptr : dir ? F(n)->in : F(n)->out; }
static int Speed(UsbNode*) { return 0; }
static int AddDone(UsbNode*, int) { return 0; }
static int OpenDefault(UsbNode*, void* t) {
	if (g_failControl) return (int)0xC0051004;
	((UsbTrb*)t)->endpoint = (void*)g_nextHandle; g_endpointAddress[(void*)g_nextHandle++] = 0; return 0;
}
static int Open(UsbNode*, int, int a, int packet, int, void* t) {
	CHECK(packet == 64);
	if (!(a & 0x80) && g_failOut) return (int)0xC0051004;
	((UsbTrb*)t)->endpoint = (void*)g_nextHandle; g_endpointAddress[(void*)g_nextHandle++] = a; return 0;
}
static int Queue(UsbNode* n, void* t) {
	UsbTrb* trb = (UsbTrb*)t;
	CHECK(g_endpointAddress.count(trb->endpoint)); CHECK(trb->callback); CHECK(trb->buffer); CHECK(trb->length);
	CHECK(trb->savedEndpoint == trb->endpoint);
	for (auto& p : g_pending) CHECK(p.trb != trb);         // never queued twice
	int a = g_endpointAddress[trb->endpoint];
	if (a == 0) {
		const BYTE* setup = (const BYTE*)(trb + 1) + (sizeof(void*) == 4 ? 4 : 0);
		if (sizeof(void*) != 4) setup = (const BYTE*)t + sizeof(UsbTrb) + 4;
		if (!(setup[0] & 0x80)) g_setRequests++;
		CHECK(setup[1] == 6 && setup[3] == 0x22);
		if (++g_controlInFlight > g_maxControl) g_maxControl = g_controlInFlight;
	}
	else if (!(a & 0x80)) g_outTransfers++;
	g_pending.push_back({ n, trb });
	return 0x1234; // a token, not a status
}
static bool Complete(UsbNode* n, bool control, const std::vector<BYTE>& data, int status) {
	for (size_t i = 0; i < g_pending.size(); i++) {
		Pending p = g_pending[i];
		bool c = g_endpointAddress[p.trb->endpoint] == 0;
		if (p.node != n || c != control) continue;
		g_pending.erase(g_pending.begin() + i);
		if (c) g_controlInFlight--;
		CHECK(data.size() <= p.trb->length);
		memcpy(p.trb->buffer, data.data(), data.size());
		*(DWORD*)(p.trb + 1) = (DWORD)data.size();
		((UsbCallback)p.trb->callback)(p.trb, status);
		return true;
	}
	return false;
}
static bool Has(const char* s) { return g_logText.find(s) != std::string::npos; }

static FakeNode* Make(WORD vid, WORD pid, BYTE number, BYTE cls, bool in, bool out) {
	FakeNode* f = new FakeNode();
	f->device = { 18, 1, 0, 2, 0, 0, 0, 64, (BYTE)vid, (BYTE)(vid >> 8), (BYTE)pid, (BYTE)(pid >> 8), 0, 1, 1, 2, 3, 1 };
	f->itf = { 9, 4, number, 0, (BYTE)(in + out), cls, 0, 0, 0,  9, 0x21, 0x11, 1, 0, 1, 0x22, 0x80, 0 };
	size_t inAt = f->itf.size();
	if (in) for (BYTE b : { 7, 5, 0x81 + number, 3, 64, 0, 1 }) f->itf.push_back(b);
	size_t outAt = f->itf.size();
	if (out) for (BYTE b : { 7, 5, 0x03, 3, 64, 0, 1 }) f->itf.push_back(b);
	for (BYTE b : { 9, 4, 99, 0, 0, 0, 0, 0, 0 }) f->itf.push_back(b); // the next interface
	f->in = in ? &f->itf[inAt] : nullptr; f->out = out ? &f->itf[outAt] : nullptr;
	return f;
}

int main() {
	g_usb = { DevDesc, ItfDesc, EpDesc, Speed, AddDone, OpenDefault, Open, Queue };
	int r = -1;

	// Devices that are not ours go to the original driver, untouched.
	FakeNode* pad = Make(0x054C, 0x0CE6, 0, 3, true, true);
	CHECK(!ProbeAddDevice(&pad->node, &r)); CHECK(!pad->node.driver); CHECK(g_pending.empty());
	FakeNode* mouse = Make(0x046D, 0xC077, 0, 3, true, false);
	CHECK(!ProbeAddDevice(&mouse->node, &r)); CHECK(!mouse->node.driver); CHECK(!ProbeRemoveDevice(&mouse->node));

	// The wheel: three interfaces, motor endpoint on the third.
	FakeNode* w[3] = { Make(0x046D, 0xC272, 0, 3, true, false), Make(0x046D, 0xC272, 1, 3, true, false), Make(0x046D, 0xC272, 2, 3, true, true) };
	for (auto f : w) { r = -1; CHECK(ProbeAddDevice(&f->node, &r)); CHECK(!NT_ERROR(r)); CHECK(f->node.driver); }
	CHECK(Has("slot 2 OUTPUT endpoint 03 (packet 64, interval 1): open status 00000000 OK"));
	CHECK(!Has("+000: 09 04 63"));                       // did not run into the next interface

	// Report descriptors, one at a time, one of them refused.
	std::vector<BYTE> desc(0x80, 0xAB);
	CHECK(Complete(&w[0]->node, true, desc, 0)); CHECK(Complete(&w[1]->node, true, {}, (int)0xC0051004)); CHECK(Complete(&w[2]->node, true, desc, 0));
	CHECK(g_maxControl == 1); CHECK(Has("rdesc slot 0 +060")); CHECK(!Has("rdesc slot 1")); CHECK(Has("rdesc slot 2"));

	// Input: first report, then a short button press, then a flood of axis noise.
	std::vector<BYTE> rep(30, 0); rep[0] = 8; rep[5] = 0x80;
	CHECK(Complete(&w[0]->node, false, rep, 0)); CHECK(Has("input slot 0 +000: 08 00 00 00 00 80"));
	g_now += 25; rep[1] = 1; CHECK(Complete(&w[0]->node, false, rep, 0)); CHECK(Has("input slot 0 +000: 08 01"));
	size_t before = g_logText.size();
	for (int i = 0; i < 200; i++) { g_now += 1; rep[4]++; CHECK(Complete(&w[0]->node, false, rep, 0)); }
	CHECK(g_logText.size() == before);                    // under 250 ms: nothing logged
	for (int i = 0; i < 400000; i++) { g_now += 1; rep[4]++; rep[1] = (BYTE)(i >> 4); CHECK(Complete(&w[0]->node, false, rep, 0)); }
	CHECK(Has("line limit reached")); CHECK(g_logText.size() < 100 * 1024);

	// Errors stop the reads instead of spinning for ever.
	int n = 0; while (Complete(&w[1]->node, false, {}, (int)0xC0051004)) n++;
	CHECK(n == 20);

	// Unplug: late callbacks must not queue anything.
	for (auto f : w) { CHECK(ProbeRemoveDevice(&f->node)); CHECK(!f->node.driver); }
	while (!g_pending.empty()) { size_t k = g_pending.size(); Complete(g_pending[0].node, false, {}, (int)0xC0051004); CHECK(g_pending.size() == k - 1); }

	// Refused endpoints, and more plug-ins than there are slots.
	g_failOut = 1; FakeNode* a = Make(0x046D, 0xC266, 2, 3, true, true);
	CHECK(ProbeAddDevice(&a->node, &r)); CHECK(!NT_ERROR(r)); CHECK(Has("open status c0051004 FAILED"));
	g_failControl = 1; FakeNode* b = Make(0x046D, 0xC266, 0, 3, true, true);
	CHECK(ProbeAddDevice(&b->node, &r)); CHECK(NT_ERROR(r)); g_failControl = 0;
	int taken = 0; for (int i = 0; i < 20; i++) taken += ProbeAddDevice(&Make(0x046D, 0xC268, 0, 3, true, false)->node, &r);
	CHECK(taken == 12 - 5); CHECK(Has("no free slot left"));

	CHECK(g_outTransfers == 0);                           // the motor never got a byte
	CHECK(g_setRequests == 0);
	printf("all probe tests passed; log size %zu bytes; motor transfers: %d\n", g_logText.size(), g_outTransfers);
	return 0;
}
