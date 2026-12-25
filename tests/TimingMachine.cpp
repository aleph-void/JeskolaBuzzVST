// Deterministic Win32 Buzz generator for direct and cross-process timing tests.
#include "buzz/MachineInterface.h"
#include <algorithm>
#include <windows.h>

namespace {
const CMachineParameter note = {pt_note, "Note", "Note", NOTE_MIN, NOTE_MAX, NOTE_NO, 0, NOTE_NO};
const CMachineParameter* params[] = {&note};
const CMachineInfo info = {
	MT_GENERATOR, MI_VERSION, 0, 1, 2, 0, 1, params, 0, nullptr,
	"Timing fixture", "Timing", "BuzzBridge", nullptr, nullptr
};

class TimingMachine : public CMachineInterface {
public:
	TimingMachine() {
		GlobalVals = nullptr; // Track-only machines are valid.
		TrackVals = tracks;
		AttrVals = nullptr;
	}

	void MidiNote(int channel, int pitch, int velocity) override {
		// Reserved for isolated bridge tests. Never used by the direct runner.
		if (channel == 15 && velocity) {
			if (pitch == 122) stallTick = true;
			if (pitch == 123) Sleep(1500);
			if (pitch == 124) ExitProcess(42);
			if (pitch == 125) delay = 1500;
			if (pitch == 126) delay = 80;
		}
		midiOn = velocity != 0;
	}
	void Stop() override { midiOn = trackOn = false; pulse = 0; }
	void SetNumTracks(int count) override { numTracks = count; }
	void Tick() override {
		if (stallTick) { Sleep(1500); stallTick = false; }
		if (tracks[0] != NOTE_NO) trackOn = tracks[0] != NOTE_OFF;
		if (numTracks == 2 && tracks[1] != NOTE_NO) trackOn = tracks[1] != NOTE_OFF;
		pulse = pMasterInfo->PosInTick == 0 ? pMasterInfo->SamplesPerTick : -1;
	}
	bool Work(float* samples, int count, int) override {
		if (delay) { Sleep(delay); delay = 0; }
		if (count < 1 || count > MAX_BUFFER_LENGTH) return false;
		// A pulse marks each Tick. The two negative levels independently
		// expose the MIDI callback and the Buzz track gate between pulses.
		std::fill_n(samples, count, (midiOn ? -8192.f : 0.f) + (trackOn ? -4096.f : 0.f));
		if (pulse) samples[0] = (float)pulse;
		pulse = 0;
		return true;
	}
private:
	DWORD delay = 0;
	bool stallTick = false;
	byte tracks[2]{};
	int numTracks = 1;
	bool midiOn = false;
	bool trackOn = false;
	int pulse = 0;
};
}

extern "C" __declspec(dllexport) const CMachineInfo* GetInfo() { return &info; }
extern "C" __declspec(dllexport) CMachineInterface* CreateMachine() { return new TimingMachine; }
