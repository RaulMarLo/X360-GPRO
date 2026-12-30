// Motor test: short, weak pushes while the A button on the wheel is held.
#pragma once
#include "probe.h"

// Strongest force this plugin can ever send, out of 32767 (12 %).
static const int MOTOR_MAX_FORCE = 3932;

// trb: opened 64-byte interrupt OUT endpoint of interface 2. buffer: 64 bytes.
void MotorAttach(UsbNode* node, UsbTrb* trb, BYTE* buffer);
void MotorDetach(UsbNode* node);
// Every joystick report of the wheel in PRO mode (30 bytes).
void MotorInput(const BYTE* report, DWORD length);
// Drops the force at once, for example when input reports fail.
void MotorAbort(const char* why);
