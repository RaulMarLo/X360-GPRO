// Motor test for the G PRO in PRO mode (046d:c272 / c268).
//
// Hold A on the wheel: one second to the left, a pause, one second to the
// right, then nothing until A is released and pressed again. Each new press is
// a little stronger, up to MOTOR_MAX_FORCE.
//
// Packet format from logitech-trueforce-linux-driver: 64 bytes,
//   01 00 00 00 | type | sequence | force LE | force LE | zeros
// 0x8000 = no force, below = left, above = right. The wheel expects a steady
// stream (1 per ms here, paced by the endpoint) and drops the force by itself
// when the stream stops. A clean end is: zero force, type 04, type 03, silence.
//
// The force goes to zero when: A is released, the test time is over, the wheel
// has turned too far, a transfer fails, input reports fail or it is unplugged.
#include "motor.h"

static const DWORD PUSH_MS = 1000;
static const DWORD PAUSE_MS = 400;
static const DWORD ARM_MS = 3000;      // after plug-in, before A does anything
static const DWORD TAIL_MS = 500;      // zero force before the stream ends
static const int SLEW = 40;            // force change per packet: no jerks
static const int MAX_TRAVEL = 3000;    // of 65536: 16 degrees at a 360 setting
static const DWORD MAX_ERRORS = 3;

static const int kPercent[] = { 4, 6, 8, 10, 12 };
static const DWORD LEVELS = sizeof(kPercent) / sizeof(kPercent[0]);

struct Motor {
	UsbNode* node;
	UsbTrb* trb;
	BYTE* buffer;
	DWORD attached;     // time of the plug-in
	volatile LONG pumping; // a packet is queued; its completion queues the next
	BYTE dead;          // too many errors: silent until replugged
	BYTE released;      // A was seen released since the last test
	BYTE running;
	BYTE cut;           // travel limit reached in this push
	BYTE phase;         // 0 left, 1 pause, 2 right
	BYTE sequence;
	BYTE tail;          // 0 zero force, 1 type 04 sent
	DWORD started;
	DWORD idleSince;
	DWORD presses;
	DWORD errors;
	DWORD packets;
	int amplitude;
	int force;
	int position;
	int phaseStart;
};

static Motor g_motor;

static void EndTest(const char* why) {
	Motor* m = &g_motor;
	if (!m->running)
		return;
	m->running = 0;
	m->force = 0;
	m->idleSince = GetTickCount();
	m->tail = 0;
	LOG("motor: test ended, %s; wheel moved %d in this step\n", why, m->position - m->phaseStart);
}

// Decides the force of the next packet.
static void Step(DWORD now) {
	Motor* m = &g_motor;
	if (!m->running) {
		m->force = 0;
		return;
	}
	DWORD t = now - m->started;
	BYTE phase = t < PUSH_MS ? 0 : t < PUSH_MS + PAUSE_MS ? 1 : 2;
	if (t >= 2 * PUSH_MS + PAUSE_MS) {
		EndTest("time is up");
		return;
	}
	if (phase != m->phase) {
		if (m->phase == 0)
			LOG("motor: left push done, wheel moved %d\n", m->position - m->phaseStart);
		m->phase = phase;
		m->phaseStart = m->position;
		m->cut = 0;
		m->force = 0;
	}
	if (phase == 1) {
		m->force = 0;
		return;
	}
	int travel = m->position - m->phaseStart;
	if (!m->cut && (travel > MAX_TRAVEL || travel < -MAX_TRAVEL)) {
		m->cut = 1;
		LOG("motor: travel limit, force off for this push, wheel moved %d\n", travel);
	}
	if (m->cut) {
		m->force = 0;
		return;
	}
	int target = phase == 0 ? -m->amplitude : m->amplitude;
	if (m->force < target)
		m->force = m->force + SLEW < target ? m->force + SLEW : target;
	else if (m->force > target)
		m->force = m->force - SLEW > target ? m->force - SLEW : target;
}

static int MotorComplete(void* trb, int status);

static void Send(BYTE type, int force) {
	Motor* m = &g_motor;
	if (force > MOTOR_MAX_FORCE)
		force = MOTOR_MAX_FORCE;
	if (force < -MOTOR_MAX_FORCE)
		force = -MOTOR_MAX_FORCE;
	BYTE* b = m->buffer;
	memset(b, 0, 64);
	b[0] = 0x01;
	b[4] = type;
	b[5] = m->sequence++;
	if (type == 0x01) {
		DWORD value = (DWORD)(0x8000 + force);
		b[6] = b[8] = (BYTE)value;
		b[7] = b[9] = (BYTE)(value >> 8);
	}
	m->trb->flags = 1;
	m->trb->callback = (void*)MotorComplete;
	m->trb->savedEndpoint = m->trb->endpoint;
	m->trb->buffer = b;
	m->trb->length = 64;
	m->packets++;
	// The result is a token, not a status; the callback carries the status.
	g_usb.queueTransfer(m->node, m->trb);
}

static void Pump() {
	Motor* m = &g_motor;
	DWORD now = GetTickCount();
	Step(now);
	if (m->running || (DWORD)(now - m->idleSince) < TAIL_MS) {
		m->tail = 0;
		Send(0x01, m->force);
	}
	else if (m->tail == 0) {
		m->tail = 1;
		Send(0x04, 0);
	}
	else if (m->tail == 1) {
		m->tail = 2;
		Send(0x03, 0);
	}
	else {
		LOG("motor: stream closed after %u packets\n", m->packets);
		InterlockedExchange(&m->pumping, 0);
	}
}

static int MotorComplete(void* trb, int status) {
	Motor* m = &g_motor;
	if (!m->node || trb != (void*)m->trb)
		return 0; // a late completion of an unplugged wheel
	if (status != 0) {
		m->errors++;
		LOG("motor: transfer status %08x\n", (DWORD)status);
		EndTest("transfer failed");
		if (m->errors >= MAX_ERRORS) {
			m->dead = 1;
			LOG("motor: stopped after %u errors\n", m->errors);
			InterlockedExchange(&m->pumping, 0);
			return 0;
		}
	}
	else {
		if (m->packets == 1)
			LOG("motor: first packet accepted\n");
		m->errors = 0;
	}
	Pump();
	return 0;
}

void MotorAttach(UsbNode* node, UsbTrb* trb, BYTE* buffer) {
	Motor* m = &g_motor;
	memset(m, 0, sizeof(*m));
	m->trb = trb;
	m->buffer = buffer;
	m->attached = GetTickCount();
	m->position = 0x8000;
	m->node = node;
	LOG("motor: ready, hold A on the wheel from 3 seconds after plug-in\n");
}

void MotorDetach(UsbNode* node) {
	Motor* m = &g_motor;
	if (!m->node || m->node != node)
		return;
	EndTest("unplugged");
	LOG("motor: %u presses, %u packets\n", m->presses, m->packets);
	m->node = NULL;
}

void MotorAbort(const char* why) {
	EndTest(why);
}

void MotorInput(const BYTE* report, DWORD length) {
	Motor* m = &g_motor;
	if (!m->node || m->dead || length < 30)
		return;
	m->position = report[4] | (report[5] << 8);
	bool held = (report[0] & 0x10) != 0; // A
	if (!held) {
		EndTest("A released");
		m->released = 1;
		return;
	}
	DWORD now = GetTickCount();
	if (m->running || !m->released)
		return;
	if ((DWORD)(now - m->attached) < ARM_MS) {
		m->released = 0; // pressed too early: needs a fresh press
		return;
	}

	m->released = 0;
	DWORD level = m->presses < LEVELS ? m->presses : LEVELS - 1;
	m->presses++;
	m->amplitude = 32767 * kPercent[level] / 100;
	m->phase = 0;
	m->cut = 0;
	m->force = 0;
	m->tail = 0;
	m->phaseStart = m->position;
	m->started = now;
	m->running = 1;
	LOG("motor: test %u at %d percent, wheel at %d\n", m->presses, kPercent[level], m->position);
	if (!InterlockedExchange(&m->pumping, 1))
		Pump();
}
