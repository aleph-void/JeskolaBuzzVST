#pragma once

#include <windows.h>
#include "BridgeIPC.h"
#include <string>
#include <vector>

namespace BuzzVst {

// Client-side bridge used by the 64-bit VST3 processor to communicate
// with the 32-bit BuzzBridgeHost32.exe process.
class BridgeClient {
public:
	BridgeClient();
	~BridgeClient();

	// Launch the 32-bit bridge host process and connect.
	// hostExePath: full path to BuzzBridgeHost32.exe
	bool Start(const std::string& hostExePath);

	// Shut down the bridge host process.
	void Stop();

	bool IsRunning() const { return processRunning; }

	// Commands - mirror the Buzz machine loader API
	bool Ping();
	bool LoadDll(const std::string& dllPath);
	bool InitMachine();
	bool Unload();
	bool SetMasterInfo(int bpm, int sampleRate, int ticksPerBeat);
	// During a block, MIDI and tick commands are queued until the following
	// Work or EndAudioBlock. Work always waits for all corresponding replies.
	void BeginAudioBlock() { batching = true; }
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

	// Both the request and all pending replies fit in the 64 KiB pipe buffers.
	static constexpr int kMaxQueuedCommands = 64;
	char commands[4096];
	uint32_t queuedBytes = 0;
	int queuedCommands = 0;
	bool batching = false;

	std::string sessionId;
	BridgePipe pipe;
	BridgeSharedMem sharedMem;
	HANDLE hProcess = nullptr;
	bool processRunning = false;
};

} // namespace BuzzVst
