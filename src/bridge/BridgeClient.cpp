#include <windows.h>
#include "BridgeClient.h"
#include <cstdio>
#include <cstring>
#include <algorithm>

namespace BuzzVst {

BridgeClient::BridgeClient()
{
	io.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	interrupt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

BridgeClient::~BridgeClient()
{
	Stop();
	if (interrupt) CloseHandle(interrupt);
	if (timer) CloseHandle(timer);
	if (io.hEvent) CloseHandle(io.hEvent);
}

bool BridgeClient::Start(const std::string& hostExePath)
{
	Stop();
	if (!io.hEvent || !timer || !interrupt || WaitForSingleObject(interrupt, 0) != WAIT_TIMEOUT)
		return false;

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
			FILE_FLAG_OVERLAPPED, nullptr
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
		HANDLE events[] = {hProcess, interrupt};
		if (WaitForMultipleObjects(2, events, FALSE, delayMs) != WAIT_TIMEOUT) break;
		if (delayMs < 64) delayMs *= 2;
	}

	if (hPipe == INVALID_HANDLE_VALUE) {
		OutputDebugStringA("[BuzzBridge64] Failed to connect to bridge pipe\n");
		Stop();
		return false;
	}

	DWORD mode = PIPE_READMODE_BYTE;
	SetNamedPipeHandleState(hPipe, &mode, nullptr, nullptr);
	pipe = hPipe;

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
	// Only the control or recovery thread tears down the session. Closing
	// the client end makes a healthy helper leave its command loop.
	if (pipe != INVALID_HANDLE_VALUE) {
		if (pending) CancelIoEx(pipe, &io);
		if (failed && hProcess) TerminateProcess(hProcess, 1);
		if (pending) {
			DWORD bytes;
			GetOverlappedResult(pipe, &io, &bytes, TRUE);
			pending = false;
		}
		CloseHandle(pipe);
		pipe = INVALID_HANDLE_VALUE;
	}

	sharedMem.Close();
	batching = false;
	failed = false;
	unreadReplies = -1;
	deadline = Clock::time_point::max();
	queuedBytes = queuedCommands = 0;

	if (hProcess) {
		// Wait briefly for graceful exit
		if (WaitForSingleObject(hProcess, 500) == WAIT_TIMEOUT) {
			TerminateProcess(hProcess, 1);
		}
		CloseHandle(hProcess);
		hProcess = nullptr;
	}
}

void BridgeClient::BeginAudioBlock(Clock::time_point end)
{
	batching = true;
	deadline = end;
	timerArmed = false;
}

bool BridgeClient::Transfer(bool write, void* data, uint32_t size)
{
	if (!IsRunning()) return false;
	auto* cursor = static_cast<char*>(data);
	while (size) {
		const bool realtime = deadline != Clock::time_point::max();
		if (realtime && Clock::now() >= deadline) break;
		const DWORD count = std::min<DWORD>(size, sizeof(ioBuffer));
		if (write) memcpy(ioBuffer, cursor, count);
		DWORD bytes = 0;
		BOOL done = write ? WriteFile(pipe, ioBuffer, count, &bytes, &io)
		                  : ReadFile(pipe, ioBuffer, count, &bytes, &io);
		if (!done) {
			if (GetLastError() != ERROR_IO_PENDING) break;
			pending = true;
			if (realtime) {
				// Arm once, lazily. Partial reads, batch flushes and oversized
				// ticks all share the time left in this callback.
				if (!timerArmed) {
					LARGE_INTEGER due;
					due.QuadPart = -std::chrono::duration_cast<std::chrono::nanoseconds>(
						deadline - Clock::now()).count() / 100;
					if (due.QuadPart >= 0 || !SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) break;
					timerArmed = true;
				}
				HANDLE events[] = {io.hEvent, timer};
				if (WaitForMultipleObjects(2, events, FALSE, 50) != WAIT_OBJECT_0) break;
			} else {
				HANDLE events[] = {interrupt, io.hEvent};
				if (WaitForMultipleObjects(2, events, FALSE, 10000) != WAIT_OBJECT_0 + 1) break;
			}
			if (!GetOverlappedResult(pipe, &io, &bytes, FALSE)) break;
			pending = false;
		}
		if (!bytes) break;
		if (!write) memcpy(cursor, ioBuffer, bytes);
		cursor += bytes;
		size -= bytes;
	}
	// Do not cancel, close, reuse ioBuffer or wait for the process here.
	if (size) {
		failed = true;
		// Audio requests only return fixed-size acknowledgements. Never
		// attempt to resume a partial write or a variable-length response.
		if (batching && !write && size <= kMaxQueuedCommands * sizeof(BridgeRespHeader))
			unreadReplies = (int)size;
	}
	return !failed;
}

bool BridgeClient::DrainLateBlock()
{
	if (!failed || unreadReplies < 0) return false;
	const auto end = Clock::now() + std::chrono::milliseconds(50);
	if (pending) {
		DWORD bytes = 0;
		if (WaitForSingleObject(io.hEvent, 50) != WAIT_OBJECT_0 ||
		    !GetOverlappedResult(pipe, &io, &bytes, FALSE) || !bytes ||
		    bytes > (DWORD)unreadReplies) return false;
		pending = false;
		unreadReplies -= (int)bytes;
	}
	// No new Work can run until all late bytes have been discarded and
	// Stop has silenced any notes whose releases fell in the lost block.
	char discard[kMaxQueuedCommands * sizeof(BridgeRespHeader)];
	deadline = end;
	timerArmed = false;
	failed = false;
	const bool ok = Read(discard, unreadReplies) && StopMachine();
	deadline = Clock::time_point::max();
	unreadReplies = -1;
	failed = !ok;
	if (ok) sharedMem.GetAudio()->hasOutput = 0;
	return ok;
}

bool BridgeClient::Request(BridgeCommand cmd, const void* payload, uint32_t size, BridgeRespHeader& reply)
{
	const BridgeCmdHeader header{cmd, size};
	return Write(&header, sizeof(header)) && (!size || Write(payload, size)) && Read(&reply, sizeof(reply));
}

bool BridgeClient::FlushAudioCommands()
{
	if (!queuedCommands) return true;
	const int count = queuedCommands;
	const uint32_t bytes = queuedBytes;
	queuedCommands = queuedBytes = 0;
	if (failed) return false;
	if (Clock::now() >= deadline) {
		// Still at a command boundary. No part of this batch was sent.
		unreadReplies = 0;
		failed = true;
		return false;
	}
	BridgeRespHeader replies[kMaxQueuedCommands];
	if (!Write(commands, bytes) || !Read(replies, count * sizeof(BridgeRespHeader))) {
		return false;
	}
	for (int i = 0; i < count; ++i) {
		if (replies[i].resp != kRespOk) return false;
	}
	return true;
}

bool BridgeClient::EndAudioBlock()
{
	const bool ok = FlushAudioCommands();
	batching = false;
	if (timerArmed) CancelWaitableTimer(timer);
	deadline = Clock::time_point::max();
	return ok && !failed;
}

bool BridgeClient::SendAndWaitOk(BridgeCommand cmd, const void* payload, uint32_t payloadSize)
{
	if (!IsRunning()) return false;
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
		// Large snapshots use the same deadline as the preceding flush.
	}
	BridgeRespHeader resp;
	return Request(cmd, payload, payloadSize, resp) && resp.resp == kRespOk;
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
	BridgeRespHeader resp;
	if (!Request(kCmdGetInfo, nullptr, 0, resp)) return false;
	if (resp.resp != kRespMachineInfo) return false;

	if (!Read(&info, sizeof(info))) return false;

	int totalParams = info.numGlobalParams + info.numTrackParams;
	params.resize(totalParams);
	if (totalParams > 0) {
		if (!Read(params.data(), totalParams * sizeof(BridgeParamInfo))) return false;
	}

	return true;
}

std::string BridgeClient::DescribeValue(int param, int value)
{
	BridgeDescribeValue dv = {};
	dv.param = param;
	dv.value = value;
	BridgeRespHeader resp;
	if (!Request(kCmdDescribeValue, &dv, sizeof(dv), resp)) return "";
	if (resp.resp != kRespDescribeValue || resp.payloadSize == 0) return "";

	std::string result(resp.payloadSize, '\0');
	if (!Read(&result[0], resp.payloadSize)) return "";
	// Remove trailing null if present
	while (!result.empty() && result.back() == '\0') result.pop_back();
	return result;
}

BridgeSharedAudio* BridgeClient::GetAudio()
{
	return IsRunning() ? sharedMem.GetAudio() : nullptr;
}

} // namespace BuzzVst
