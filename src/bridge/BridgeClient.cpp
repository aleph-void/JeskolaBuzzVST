#include <windows.h>
#include "BridgeClient.h"
#include <cstdio>
#include <cstring>

namespace BuzzVst {

BridgeClient::BridgeClient()
{
}

BridgeClient::~BridgeClient()
{
	Stop();
}

bool BridgeClient::Start(const std::string& hostExePath)
{
	Stop();

	// Generate a unique session ID from current time + process ID
	LARGE_INTEGER counter;
	QueryPerformanceCounter(&counter);
	char idBuf[64];
	snprintf(idBuf, sizeof(idBuf), "%u_%lld", GetCurrentProcessId(), counter.QuadPart);
	sessionId = idBuf;

	// Launch the 32-bit host process
	std::string cmdLine = "\"" + hostExePath + "\" " + sessionId;

	char dbg[512];
	snprintf(dbg, sizeof(dbg), "[BuzzBridge64] Launching: %s\n", cmdLine.c_str());
	OutputDebugStringA(dbg);

	STARTUPINFOA si = {};
	si.cb = sizeof(si);
	si.dwFlags = STARTF_USESHOWWINDOW;
	si.wShowWindow = SW_HIDE;

	PROCESS_INFORMATION pi = {};

	if (!CreateProcessA(
		nullptr,
		(char*)cmdLine.c_str(),
		nullptr, nullptr,
		FALSE,
		CREATE_NO_WINDOW,
		nullptr, nullptr,
		&si, &pi))
	{
		snprintf(dbg, sizeof(dbg), "[BuzzBridge64] CreateProcess failed (error %lu)\n", GetLastError());
		OutputDebugStringA(dbg);
		return false;
	}

	snprintf(dbg, sizeof(dbg), "[BuzzBridge64] Process launched (PID %lu), waiting for pipe...\n", pi.dwProcessId);
	OutputDebugStringA(dbg);

	hProcess = pi.hProcess;
	CloseHandle(pi.hThread);
	processRunning = true;

	// Wait for the pipe to become available.
	// The host process needs time to start up and create the pipe.
	// WaitNamedPipe only works if the pipe already exists, so we poll
	// with CreateFile attempts and a short wait on the child process.
	std::string pipeName = BridgePipeName(sessionId);
	snprintf(dbg, sizeof(dbg), "[BuzzBridge64] Waiting for pipe: %s\n", pipeName.c_str());
	OutputDebugStringA(dbg);

	HANDLE hPipe = INVALID_HANDLE_VALUE;
	const ULONGLONG started = GetTickCount64();
	DWORD delayMs = 1;
	for (int attempt = 0; GetTickCount64() - started < 10000; ++attempt) {
		hPipe = CreateFileA(
			pipeName.c_str(),
			GENERIC_READ | GENERIC_WRITE,
			0, nullptr,
			OPEN_EXISTING,
			0, nullptr
		);

		if (hPipe != INVALID_HANDLE_VALUE) {
			snprintf(dbg, sizeof(dbg), "[BuzzBridge64] Pipe connected on attempt %d\n", attempt + 1);
			OutputDebugStringA(dbg);
			break;
		}

		DWORD err = GetLastError();
		if (err != ERROR_FILE_NOT_FOUND && err != ERROR_PIPE_BUSY) {
			snprintf(dbg, sizeof(dbg), "[BuzzBridge64] Pipe open failed with unexpected error %lu\n", err);
			OutputDebugStringA(dbg);
			break;
		}

		// A fixed 100 ms sleep kept a ready machine muted during startup.
		// Back off for slow loaders and wake immediately if the child exits.
		if (WaitForSingleObject(hProcess, delayMs) != WAIT_TIMEOUT) break;
		if (delayMs < 64) delayMs *= 2;
	}

	if (hPipe == INVALID_HANDLE_VALUE) {
		OutputDebugStringA("[BuzzBridge64] Failed to connect to bridge pipe\n");
		Stop();
		return false;
	}

	DWORD mode = PIPE_READMODE_BYTE;
	SetNamedPipeHandleState(hPipe, &mode, nullptr, nullptr);
	pipe.SetHandle(hPipe);

	// The host creates the pipe before the audio mapping. A ping confirms
	// that it has finished initialization, even when we connected immediately.
	if (!Ping() || !sharedMem.Open(BridgeSharedMemName(sessionId), sizeof(BridgeSharedAudio))) {
		OutputDebugStringA("[BuzzBridge64] Bridge initialization failed\n");
		Stop();
		return false;
	}

	return true;
}

void BridgeClient::Stop()
{
	if (pipe.IsValid()) {
		// Do not wait on a synchronous pipe read before the timed process wait.
		pipe.SendCommand(kCmdShutdown);
	}

	pipe.Close();
	sharedMem.Close();
	batching = false;
	queuedBytes = queuedCommands = 0;

	if (hProcess) {
		// Wait briefly for graceful exit
		if (WaitForSingleObject(hProcess, 2000) == WAIT_TIMEOUT) {
			TerminateProcess(hProcess, 1);
		}
		CloseHandle(hProcess);
		hProcess = nullptr;
	}

	processRunning = false;
}

bool BridgeClient::FlushAudioCommands()
{
	if (!queuedCommands) return true;
	const int count = queuedCommands;
	const uint32_t bytes = queuedBytes;
	queuedCommands = queuedBytes = 0;
	BridgeRespHeader replies[kMaxQueuedCommands];
	if (!pipe.WriteAll(commands, bytes) || !pipe.ReadAll(replies, count * sizeof(BridgeRespHeader))) {
		// A partial batch cannot be retried on the same byte stream.
		pipe.Close();
		processRunning = false;
		return false;
	}
	for (int i = 0; i < count; ++i) {
		if (replies[i].resp != kRespOk) return false;
	}
	return true;
}

bool BridgeClient::EndAudioBlock()
{
	batching = false;
	return FlushAudioCommands();
}

bool BridgeClient::SendAndWaitOk(BridgeCommand cmd, const void* payload, uint32_t payloadSize)
{
	if (!pipe.IsValid()) return false;
	if (batching) {
		// The pipe is a byte stream. Keep the existing command framing and
		// response order, but avoid a round trip for every note and tick.
		const BridgeCmdHeader header{cmd, payloadSize};
		const size_t bytes = sizeof(header) + payloadSize;
		if (queuedCommands == kMaxQueuedCommands || queuedBytes + bytes > sizeof(commands)) {
			if (!FlushAudioCommands()) return false;
		}
		if (bytes <= sizeof(commands)) {
			memcpy(commands + queuedBytes, &header, sizeof(header));
			queuedBytes += sizeof(header);
			if (payloadSize) memcpy(commands + queuedBytes, payload, payloadSize);
			queuedBytes += payloadSize;
			++queuedCommands;
			return cmd != kCmdWork || FlushAudioCommands();
		}
		// Large initial parameter snapshots use the original synchronous path.
	}
	if (!pipe.SendCommand(cmd, payload, payloadSize)) return false;

	BridgeRespHeader resp;
	if (!pipe.ReadResponse(resp)) return false;
	return resp.resp == kRespOk;
}

bool BridgeClient::Ping()
{
	return SendAndWaitOk(kCmdPing);
}

bool BridgeClient::LoadDll(const std::string& dllPath)
{
	return SendAndWaitOk(kCmdLoadDll, dllPath.c_str(), (uint32_t)dllPath.size());
}

bool BridgeClient::InitMachine()
{
	return SendAndWaitOk(kCmdInitMachine);
}

bool BridgeClient::Unload()
{
	return SendAndWaitOk(kCmdUnload);
}

bool BridgeClient::SetMasterInfo(int bpm, int sampleRate, int ticksPerBeat)
{
	BridgeMasterInfo mi = {};
	mi.beatsPerMin = bpm;
	mi.samplesPerSec = sampleRate;
	mi.ticksPerBeat = ticksPerBeat;
	return SendAndWaitOk(kCmdSetMasterInfo, &mi, sizeof(mi));
}

bool BridgeClient::Tick(const std::vector<BridgeTickParam>& params)
{
	uint32_t size = (uint32_t)(params.size() * sizeof(BridgeTickParam));
	return SendAndWaitOk(kCmdTick, params.empty() ? nullptr : params.data(), size);
}

bool BridgeClient::Work(int numSamples, int workMode)
{
	BridgeWorkCmd wcmd = {};
	wcmd.numSamples = numSamples;
	wcmd.workMode = workMode;
	return SendAndWaitOk(kCmdWork, &wcmd, sizeof(wcmd));
}

bool BridgeClient::StopMachine()
{
	return SendAndWaitOk(kCmdStop);
}

bool BridgeClient::SendMidiNote(int channel, int note, int velocity)
{
	BridgeMidiNote mn = {};
	mn.channel = channel;
	mn.note = note;
	mn.velocity = velocity;
	return SendAndWaitOk(kCmdMidiNote, &mn, sizeof(mn));
}

bool BridgeClient::SendMidiCC(int controller, int channel, int value)
{
	BridgeMidiCC cc = {};
	cc.controller = controller;
	cc.channel = channel;
	cc.value = value;
	return SendAndWaitOk(kCmdMidiCC, &cc, sizeof(cc));
}

bool BridgeClient::SetNumTracks(int numTracks)
{
	int32_t n = (int32_t)numTracks;
	return SendAndWaitOk(kCmdSetNumTracks, &n, sizeof(n));
}

bool BridgeClient::LoadWave(int slotIndex, const std::string& wavPath)
{
	BridgeLoadWave lw = {};
	lw.slotIndex = slotIndex;
	lw.pathLen = (int32_t)wavPath.size();

	// Build payload: BridgeLoadWave struct + path string
	std::vector<char> payload(sizeof(lw) + wavPath.size());
	memcpy(payload.data(), &lw, sizeof(lw));
	memcpy(payload.data() + sizeof(lw), wavPath.c_str(), wavPath.size());

	char dbg[512];
	snprintf(dbg, sizeof(dbg), "[BuzzBridge64] LoadWave: slot=%d path='%s'\n", slotIndex, wavPath.c_str());
	OutputDebugStringA(dbg);

	return SendAndWaitOk(kCmdLoadWave, payload.data(), (uint32_t)payload.size());
}

bool BridgeClient::ClearWaves()
{
	return SendAndWaitOk(kCmdClearWaves);
}

bool BridgeClient::GetMachineInfo(BridgeMachineInfo& info, std::vector<BridgeParamInfo>& params)
{
	if (!pipe.IsValid()) return false;
	if (!pipe.SendCommand(kCmdGetInfo)) return false;

	BridgeRespHeader resp;
	if (!pipe.ReadResponse(resp)) return false;
	if (resp.resp != kRespMachineInfo) return false;

	if (!pipe.ReadAll(&info, sizeof(info))) return false;

	int totalParams = info.numGlobalParams + info.numTrackParams;
	params.resize(totalParams);
	if (totalParams > 0) {
		if (!pipe.ReadAll(params.data(), totalParams * sizeof(BridgeParamInfo))) return false;
	}

	return true;
}

std::string BridgeClient::DescribeValue(int param, int value)
{
	if (!pipe.IsValid()) return "";

	BridgeDescribeValue dv = {};
	dv.param = param;
	dv.value = value;
	if (!pipe.SendCommand(kCmdDescribeValue, &dv, sizeof(dv))) return "";

	BridgeRespHeader resp;
	if (!pipe.ReadResponse(resp)) return "";
	if (resp.resp != kRespDescribeValue || resp.payloadSize == 0) return "";

	std::string result(resp.payloadSize, '\0');
	if (!pipe.ReadAll(&result[0], resp.payloadSize)) return "";
	// Remove trailing null if present
	while (!result.empty() && result.back() == '\0') result.pop_back();
	return result;
}

BridgeSharedAudio* BridgeClient::GetAudio()
{
	return sharedMem.GetAudio();
}

} // namespace BuzzVst
