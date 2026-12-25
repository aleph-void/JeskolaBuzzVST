#pragma once

#include <windows.h>
#include "BridgeIPC.h"
#include <string>
#include <vector>
#include <chrono>

namespace BuzzVst {

// Client-side bridge used by the 64-bit VST3 processor to communicate
// with the 32-bit BuzzBridgeHost32.exe process.
class BridgeClient {
public:
	BridgeClient();
	~BridgeClient();
	BridgeClient(const BridgeClient&) = delete;
	BridgeClient& operator=(const BridgeClient&) = delete;

	// Launch the 32-bit bridge host process and connect.
	// hostExePath: full path to BuzzBridgeHost32.exe
	bool Start(const std::string& hostExePath);

	// Shut down the bridge host process.
	void Stop();
	// Allow teardown to interrupt a recovery load before joining the worker.
	void InterruptControlWaits() { SetEvent(interrupt); }
	void ResumeControlWaits() { ResetEvent(interrupt); }

	bool IsRunning() const { return pipe != INVALID_HANDLE_VALUE && !failed; }
	bool Failed() const { return failed; }
	// Worker only. Reuse a late session only after accounting for every
	// outstanding reply and resetting the machine.
	bool DrainLateBlock();

	// Commands - mirror the Buzz machine loader API
	bool Ping();
	bool LoadDll(const std::string& dllPath);
	bool InitMachine();
	bool Unload();
	bool SetMasterInfo(int bpm, int sampleRate, int ticksPerBeat);
	// During a block, MIDI and tick commands are queued until the following
	// Work or EndAudioBlock. A deadline covers the entire block.
	using Clock = std::chrono::steady_clock;
	void BeginAudioBlock(Clock::time_point deadline = Clock::time_point::max());
	bool EndAudioBlock();
	bool Tick(const std::vector<BridgeTickParam>& params);
	bool Work(int numSamples, int workMode);
	bool StopMachine();
	bool SendMidiNote(int channel, int note, int velocity);
	bool SendMidiCC(int controller, int channel, int value);
	bool SetNumTracks(int numTracks);
	bool LoadWave(int slotIndex, const std::string& wavPath);
	bool ClearWaves();
	bool GetMachineInfo(BridgeMachineInfo& info, std::vector<BridgeParamInfo>& params);
	std::string DescribeValue(int param, int value);

	// Access shared audio memory
	BridgeSharedAudio* GetAudio();

private:
	bool SendAndWaitOk(BridgeCommand cmd, const void* payload = nullptr, uint32_t payloadSize = 0);
	bool FlushAudioCommands();
	bool Transfer(bool write, void* data, uint32_t size);
	bool Read(void* data, uint32_t size) { return Transfer(false, data, size); }
	bool Write(const void* data, uint32_t size) { return Transfer(true, const_cast<void*>(data), size); }
	bool Request(BridgeCommand cmd, const void* payload, uint32_t size, BridgeRespHeader& reply);

	// Both the request and all pending replies fit in the 64 KiB pipe buffers.
	static constexpr int kMaxQueuedCommands = 64;
	char commands[4096];
	uint32_t queuedBytes = 0;
	int queuedCommands = 0;
	bool batching = false;

	std::string sessionId;
	// Exactly one operation can be pending. A timeout quarantines the
	// session. The kernel never holds a pointer into a caller's stack.
	HANDLE pipe = INVALID_HANDLE_VALUE;
	OVERLAPPED io{};
	char ioBuffer[4096];
	bool pending = false;
	bool failed = false;
	int unreadReplies = -1;
	Clock::time_point deadline = Clock::time_point::max();
	HANDLE timer = nullptr;
	HANDLE interrupt = nullptr;
	bool timerArmed = false;
	BridgeSharedMem sharedMem;
	HANDLE hProcess = nullptr;
};

} // namespace BuzzVst
