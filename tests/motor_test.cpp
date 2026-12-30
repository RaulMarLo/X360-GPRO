// Runs the motor test against a simulated G PRO: 1 ms per packet, and a rim
// that turns when it is pushed. Every packet is checked.
#include "../plugin/motor.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <algorithm>
#include <string>
#include <vector>

static std::string g_logText;
static DWORD g_now = 5000;
void hid_log(const char* f, ...) { char b[512]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a); g_logText += b; }
DWORD GetTickCount() { return g_now; }
int ShimAddressValid(const void* p) { return p != nullptr; }
#define CHECK(x) do { if (!(x)) { printf("%s", g_logText.c_str()); printf("FAILED line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static bool Has(const char* s) { return g_logText.find(s) != std::string::npos; }

struct FakeNode { UsbNode node; BYTE rest[24]; BYTE number; WORD product; };
static BYTE g_device[18] = { 18, 1, 0, 2, 0, 0, 0, 64, 0x6D, 0x04, 0, 0, 0, 1, 1, 2, 3, 1 };
static BYTE g_itf[3][9 + 7 + 7 + 9];
static const BYTE* DevDesc(UsbNode* n) { WORD p = ((FakeNode*)n)->product; g_device[10] = (BYTE)p; g_device[11] = p >> 8; return g_device; }
static const BYTE* ItfDesc(UsbNode* n) { return g_itf[((FakeNode*)n)->number]; }
static const BYTE* EpDesc(UsbNode* n, int i, int, int dir) { BYTE k = ((FakeNode*)n)->number; return i ? nullptr : dir ? g_itf[k] + 9 : k == 2 ? g_itf[k] + 16 : nullptr; }
static int Speed(UsbNode*) { return 0; }
static int AddDone(UsbNode*, int) { return 0; }
static int OpenDefault(UsbNode*, void* t) { ((UsbTrb*)t)->endpoint = (void*)1; return 0; }
static int Open(UsbNode*, int, int a, int, int, void* t) { ((UsbTrb*)t)->endpoint = (void*)(uintptr_t)a; return 0; }

static UsbTrb *g_out, *g_in[3];
static UsbNode *g_outNode;
static int g_seq = -1, g_force, g_peak, g_packets, g_type04, g_type03, g_lastType;
static std::vector<int> g_forces;
static int Queue(UsbNode* n, void* t) {
	UsbTrb* trb = (UsbTrb*)t; uintptr_t ep = (uintptr_t)trb->endpoint;
	CHECK(trb->callback && trb->buffer && trb->length && trb->savedEndpoint == trb->endpoint);
	if (ep == 0x03) {
		CHECK(!g_out);                                   // one transfer at a time
		CHECK(trb->flags == 1 && trb->length == 64);
		const BYTE* b = (const BYTE*)trb->buffer;
		CHECK(b[0] == 1 && !b[1] && !b[2] && !b[3]);
		if (g_seq >= 0) CHECK(b[5] == (BYTE)(g_seq + 1));
		g_seq = b[5];
		for (int i = 10; i < 64; i++) CHECK(b[i] == 0);
		if (b[4] == 1) {
			CHECK(b[6] == b[8] && b[7] == b[9]);
			int f = (b[6] | b[7] << 8) - 0x8000;
			CHECK(abs(f) <= MOTOR_MAX_FORCE);
			CHECK(abs(f) <= abs(g_force) || abs(f - g_force) <= 40); // no jumps up
			g_force = f; if (abs(f) > g_peak) g_peak = abs(f);
			g_forces.push_back(f);
		}
		else {
			CHECK(b[4] == 4 || b[4] == 3); CHECK(g_force == 0); // only ever after zero force
			if (b[4] == 3) CHECK(g_lastType == 4);
			(b[4] == 4 ? g_type04 : g_type03)++;
		}
		g_lastType = b[4]; g_packets++;
		g_out = trb; g_outNode = n;
	}
	else if (ep & 0x80) g_in[(ep & 0x7F) - 1] = trb;
	return 0x1234;
}

static double g_pos = 32768, g_speed; static bool g_a, g_free, g_right, g_left;
static void Report(int status = 0) {
	UsbTrb* t = g_in[0]; if (!t) return; g_in[0] = nullptr;
	BYTE r[30] = { 8 }; int p = (int)g_pos; p = p < 0 ? 0 : p > 65535 ? 65535 : p;
	if (g_a) r[0] |= 0x10;
	if (g_right) r[1] |= 1;
	if (g_left) r[1] |= 2;
	r[4] = (BYTE)p; r[5] = p >> 8;
	memcpy(t->buffer, r, 30); *(DWORD*)(t + 1) = 30;
	((UsbCallback)t->callback)(t, status);
}
static void Ms(int n, int outStatus = 0) {
	while (n--) {
		g_now++;
		// A free rim speeds up under force; a held one gives a little.
		if (g_free) { g_speed = g_speed * 0.995 + g_force * 0.0002; g_pos += g_speed; }
		else g_pos = 32768 + g_force * 0.1;
		Report();
		if (g_out) { UsbTrb* t = g_out; g_out = nullptr; *(DWORD*)(t + 1) = 64; ((UsbCallback)t->callback)(t, outStatus); }
	}
}
static FakeNode* w[3];
static void Plug(WORD product) {
	int r; g_seq = -1; g_out = nullptr; g_force = 0;
	for (BYTE i = 0; i < 3; i++) { w[i] = new FakeNode(); w[i]->number = i; w[i]->product = product; CHECK(ProbeAddDevice(&w[i]->node, &r)); }
}
static void Unplug() { for (auto f : w) CHECK(ProbeRemoveDevice(&f->node)); }
static void Press(int hold) { g_a = true; Ms(hold); g_a = false; Ms(1); }

int main() {
	for (BYTE i = 0; i < 3; i++) {
		BYTE d[] = { 9, 4, i, 0, 1, 3, 0, 0, 0,  7, 5, (BYTE)(0x81 + i), 3, 64, 0, 1,  7, 5, 3, 3, 64, 0, 1,  9, 4, 99, 0, 0, 0, 0, 0, 0 };
		if (i != 2) d[17] = 1; // no output endpoint: end the walk there
		memcpy(g_itf[i], d, sizeof(d));
	}
	g_usb = { DevDesc, ItfDesc, EpDesc, Speed, AddDone, OpenDefault, Open, Queue };

	// Nothing is sent by plugging in, waiting, or pressing A too early.
	Plug(0xC272); Ms(1000); Press(500); Ms(1000); CHECK(g_packets == 0);
	// A held across the 3 second mark: still nothing until it was released.
	g_a = true; Ms(3000); CHECK(g_packets == 0); g_a = false; Ms(700); CHECK(g_packets == 0);
	Unplug(); g_logText.clear();

	// Full test: left first, then a pause, then right, then silence.
	Plug(0xC272); Ms(3100); CHECK(g_packets == 0);
	g_a = true; Ms(2350); CHECK(g_force > 0); Ms(60); CHECK(g_force == 0); int n;
	Ms(5000);                                              // A still held: no second round
	CHECK(!g_out); CHECK(g_type04 == 1 && g_type03 == 1); CHECK(g_peak == 32767 * 4 / 100);
	int silent = g_packets; Ms(2000); CHECK(g_packets == silent);
	CHECK(*std::min_element(g_forces.begin(), g_forces.end()) == -g_peak); CHECK(g_forces[200] < 0 && g_forces[1200] == 0 && g_forces[1800] > 0);
	CHECK(Has("motor: first packet accepted")); CHECK(Has("stream closed"));
	g_a = false; Ms(10);

	// Each press is stronger, never above the limit.
	for (int i = 0; i < 8; i++) { Press(2500); Ms(700); }
	CHECK(g_peak == 32767 * 12 / 100); CHECK(g_peak <= MOTOR_MAX_FORCE);

	// Letting go of A: zero force with the next packet.
	g_a = true; Ms(500); CHECK(g_force < 0); g_a = false; Ms(2); CHECK(g_force == 0); Ms(700); CHECK(!g_out);
	// Pressed again while the zero-force tail is running.
	Press(300); Ms(100); g_a = true; Ms(300); CHECK(g_force < 0); g_a = false; Ms(700); CHECK(!g_out && g_force == 0);

	// Nobody holds the rim: the travel limit cuts each push.
	g_free = true; g_pos = 32768; g_speed = 0; g_logText.clear();
	g_a = true; int cutAt = 0; for (int i = 0; i < 1000 && !cutAt; i++) { Ms(1); if (Has("travel limit")) cutAt = i; }
	CHECK(cutAt); Ms(2); CHECK(g_force == 0); CHECK(g_pos > 32768 - 3000 - 400);
	g_a = false; Ms(700); g_free = false; g_speed = 0;
	// The same to the right, with the rim held during the left push.
	g_logText.clear(); g_a = true; Ms(1405); CHECK(!Has("travel limit")); g_free = true; g_pos = 32768; g_speed = 0;
	for (int i = 0; i < 900 && !Has("travel limit"); i++) Ms(1);
	CHECK(Has("travel limit")); Ms(2); CHECK(g_force == 0); CHECK(g_pos < 32768 + 3000 + 400);
	g_a = false; Ms(700); g_free = false; g_speed = 0;

	// Paddles are counted, however short the pull is.
	for (int i = 0; i < 5; i++) { g_right = true; Ms(1); g_right = false; Ms(1); }
	g_left = true; Ms(1); g_left = false; Ms(1);
	CHECK(Has("paddle: RIGHT pull 5") && Has("paddle: LEFT pull 1"));

	// Input reports fail while pushing: force off.
	g_a = true; Ms(300); CHECK(g_force < 0); g_in[0] ? Report((int)0xC0051004) : (void)0;
	{ UsbTrb* t = g_out; g_out = nullptr; ((UsbCallback)t->callback)(t, 0); } CHECK(g_force == 0); g_a = false; Ms(700);

	// Motor transfers fail: force off, then silence for good.
	g_a = true; Ms(300); CHECK(g_force < 0); Ms(1, (int)0xC0051004); CHECK(g_force == 0); Ms(5, (int)0xC0051004);
	CHECK(!g_out); CHECK(Has("stopped after 3 errors")); g_a = false; Ms(5); n = g_packets; Press(500); CHECK(g_packets == n);

	// Unplugged in the middle of a push: a late completion sends nothing.
	Unplug(); CHECK(Has("total RIGHT 5, LEFT 1")); Plug(0xC272); Ms(3100); g_a = true; Ms(300); CHECK(g_force < 0 && g_out);
	UsbTrb* late = g_out; Unplug(); g_out = nullptr; n = g_packets; ((UsbCallback)late->callback)(late, (int)0xC0051004); ((UsbCallback)late->callback)(late, 0);
	CHECK(g_packets == n && !g_out); g_a = false;

	// Any other mode or wheel: never a packet.
	g_in[0] = nullptr; g_logText.clear(); Plug(0xC26E); Ms(3100); Press(1000); CHECK(g_packets == n); CHECK(Has("only runs in PRO mode"));
	printf("all motor tests passed; strongest force sent: %d of 32767\n", g_peak);
	return 0;
}
