#include "BuzzProcessor.h"
#include "ParameterMapping.h"

#include "pluginterfaces/base/ibstream.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "base/source/fstreamer.h"

#include <cstring>
#include <algorithm>

namespace BuzzVst {

BuzzProcessor::BuzzProcessor()
{
	processContextRequirements.needTempo();
	blockEvents.reserve(256);
	automation.reserve(kMaxGlobalParams + kMaxTracks * kMaxTrackParams + 1);
	memset(workBufLeft, 0, sizeof(workBufLeft));
	memset(workBufRight, 0, sizeof(workBufRight));
}

BuzzProcessor::~BuzzProcessor()
{
#ifdef BUZZVST_64BIT
	stopRecovery();
#endif
	loader.Unload();
}

tresult PLUGIN_API BuzzProcessor::initialize(FUnknown* context)
{
	tresult result = AudioEffect::initialize(context);
	if (result != kResultOk)
		return result;

	// Let subclass set up audio buses
	setupBuses();

	// Add event input for MIDI
	addEventInput(STR16("Event In"), 1);

	return kResultOk;
}

tresult PLUGIN_API BuzzProcessor::terminate()
{
#ifdef BUZZVST_64BIT
	stopRecovery();
#endif
	std::lock_guard<std::recursive_mutex> lock(machineMutex);
#ifdef BUZZVST_64BIT
	bridge.Stop();
#else
	loader.Unload();
#endif
	machineReady = false;
	return AudioEffect::terminate();
}

tresult PLUGIN_API BuzzProcessor::setActive(TBool state)
{
	std::lock_guard<std::recursive_mutex> lock(machineMutex);
	if (state) {
		if (!dllPath.empty() && !machineReady) {
			loadBuzzMachine(dllPath);
		}
		resetTiming();
		resamplerOutL.reset();
		resamplerOutR.reset();
		resamplerInL.reset();
		resamplerInR.reset();
		sharedOutputHistory = true;
	} else {
		if (machineReady) {
#ifdef BUZZVST_64BIT
			bridge.StopMachine();
#else
			loader.StopMachine();
#endif
		}
	}

	return AudioEffect::setActive(state);
}

tresult PLUGIN_API BuzzProcessor::setupProcessing(ProcessSetup& newSetup)
{
	std::lock_guard<std::recursive_mutex> lock(machineMutex);
	// Keep the phase arithmetic and buffer sizes defined for invalid host setups.
	if (!std::isfinite(newSetup.sampleRate) || newSetup.sampleRate < 1000 ||
	    newSetup.sampleRate > 1000000)
		return kInvalidArgument;
	tresult result = AudioEffect::setupProcessing(newSetup);
	if (result != kResultOk) return result;

	// Determine if resampling is needed (host rate differs from Buzz's 44100)
	updateResamplers();

	// Both generators and effects run at the machine rate.
	double machineRate = shouldResample() ? kBuzzMachineRate : newSetup.sampleRate;
	if (machineReady) {
#ifdef BUZZVST_64BIT
		bridge.SetMasterInfo(125, (int)machineRate, 4);
#else
		loader.UpdateMasterInfo(125.0, machineRate);
#endif
	}
	resetTiming();

	return result;
}

void BuzzProcessor::updateResamplers()
{
	needsResampling = (std::abs(processSetup.sampleRate - kBuzzMachineRate) > 1.0);

#ifdef BUZZVST_64BIT
	if (!needsResampling) {
		const int frames = std::clamp<int>(processSetup.maxSamplesPerBlock, 1, 65536);
		resampleBufOutL.resize(frames);
		resampleBufOutR.resize(frames);
	}
#endif
	if (needsResampling) {
		// Output: upsample machine rate (44100) -> host rate
		resamplerOutL.init(kBuzzMachineRate, processSetup.sampleRate);
		resamplerOutR.init(kBuzzMachineRate, processSetup.sampleRate);
		sharedOutputHistory = true;
		// Input: downsample host rate -> machine rate (44100) - used by effects
		resamplerInL.init(processSetup.sampleRate, kBuzzMachineRate);
		resamplerInR.init(processSetup.sampleRate, kBuzzMachineRate);

		// Allow for the starting phase and the unconsumed effect input tail.
		int host = std::clamp<int>(processSetup.maxSamplesPerBlock, 1, 65536);
		int machine = (int)std::ceil(host * kBuzzMachineRate / processSetup.sampleRate) + 1;
		resampleBufOutL.resize(machine);
		resampleBufOutR.resize(machine);
		// After rendering, the left input buffer doubles as host-rate scratch
		// for in-place bypass. No machine reads it during output conversion.
		resampleBufInL.resize(std::max(host, machine));
		resampleBufInR.resize(machine);
		int buffered = host + 2 * (int)std::ceil(processSetup.sampleRate / kBuzzMachineRate) + 2;
		resamplerInL.reserveInput(buffered);
		resamplerInR.reserveInput(buffered);
	}
}

int BuzzProcessor::computeMachineSamples(int hostSamples) const
{
	return shouldResample() ? resamplerOutL.inputSamplesRequired(hostSamples) : hostSamples;
}

tresult PLUGIN_API BuzzProcessor::canProcessSampleSize(int32 symbolicSampleSize)
{
	// We only support 32-bit float (Buzz machines use floats)
	if (symbolicSampleSize == kSample32)
		return kResultTrue;
	return kResultFalse;
}

tresult PLUGIN_API BuzzProcessor::process(ProcessData& data)
{
	if (data.numSamples < 0 || data.numSamples > 65536) return kResultOk;
#ifdef BUZZVST_64BIT
	const auto started = BridgeClient::Clock::now();
#endif
	auto silence = [&] {
		if (data.numSamples == 0 || data.numOutputs <= 0 || !data.outputs) return;
		auto& bus = data.outputs[0];
		for (int32 ch = 0; ch < bus.numChannels; ++ch) {
			if (bus.channelBuffers32 && bus.channelBuffers32[ch])
				memset(bus.channelBuffers32[ch], 0, data.numSamples * sizeof(float));
		}
		bus.silenceFlags = (1ULL << bus.numChannels) - 1;
	};
#ifdef BUZZVST_64BIT
	auto fallback = [&] {
		if (!acceptsMachineType(MT_EFFECT) || !data.inputs || data.numInputs < 1 ||
		    data.inputs[0].numChannels < 1 || !data.inputs[0].channelBuffers32) {
			silence();
			return;
		}
		if (!data.outputs || data.numOutputs < 1 || !data.outputs[0].channelBuffers32) return;
		auto& in = data.inputs[0];
		auto& out = data.outputs[0];
		for (int ch = 0; ch < out.numChannels; ++ch) {
			auto* dst = out.channelBuffers32[ch];
			auto* src = in.channelBuffers32[std::min<int>(ch, in.numChannels - 1)];
			if (!dst || dst == src) continue;
			if (src) std::copy_n(src, data.numSamples, dst);
			else std::fill_n(dst, data.numSamples, 0.f);
		}
		out.silenceFlags = 0;
	};
	if (recovering.load()) {
		fallback();
		return kResultOk;
	}
#endif
	std::unique_lock<std::recursive_mutex> lock(machineMutex, std::try_to_lock);
	if (!lock.owns_lock()) {
		rememberReleases(data.inputEvents);
		silence();
		return kResultOk;
	}

	const bool startBypass = bBypass;
	const auto bypassStart = processParameterChanges(data.inputParameterChanges);
#ifdef BUZZVST_64BIT
	if (!machineReady && !activeBridgeDll.empty()) {
		applyParameterChanges(INT32_MAX);
		fallback();
		return kResultOk;
	}
#endif
	if (data.numSamples == 0 || data.numOutputs == 0 || !data.outputs ||
	    !machineReady || loader.IsFaulted() || data.outputs[0].numChannels < 1 ||
	    !data.outputs[0].channelBuffers32 || !data.outputs[0].channelBuffers32[0]) {
		// Hosts can flush parameters without providing any audio buffers.
		applyParameterChanges(INT32_MAX);
		silence();
		return kResultOk;
	}

	collectMidiEvents(data.inputEvents);
	float** hostOutputs = data.outputs[0].channelBuffers32;
	int32 numOutputChannels = std::min<int32>(2, data.outputs[0].numChannels);
	if (numOutputChannels == 2 && !hostOutputs[1]) numOutputChannels = 1;

	float** hostInputs = nullptr;
	int32 numInputChannels = 0;
	if (data.numInputs > 0) {
		hostInputs = data.inputs[0].channelBuffers32;
		numInputChannels = data.inputs[0].numChannels;
	}

	// --- Resampling preamble: swap to intermediate buffers at machine rate ---
	float** outputs = hostOutputs;
	float** inputs = hostInputs;
	int32 processSamples = data.numSamples;    // samples for the chunk loop
	int32 machineSamples = 0;                  // only set when resampling

	float* resOutPtrs[2] = {};
	float* resInPtrs[2] = {};

	if (shouldResample()) {
		machineSamples = computeMachineSamples(data.numSamples);

		// Fallback for hosts exceeding their negotiated maximum.
		int bufferSamples = std::max(1, machineSamples);
		if ((int)resampleBufOutL.size() < bufferSamples) {
			resampleBufOutL.resize(bufferSamples);
			resampleBufOutR.resize(bufferSamples);
		}
		memset(resampleBufOutL.data(), 0, machineSamples * sizeof(float));
		memset(resampleBufOutR.data(), 0, machineSamples * sizeof(float));
		resOutPtrs[0] = resampleBufOutL.data();
		resOutPtrs[1] = resampleBufOutR.data();

		// Downsample host inputs for effects
		if (hostInputs && numInputChannels > 0 && hostInputs[0]) {
			if ((int)resampleBufInR.size() < bufferSamples) {
				resampleBufInL.resize(bufferSamples);
				resampleBufInR.resize(bufferSamples);
			}
			resInPtrs[0] = resampleBufInL.data();
			resamplerInL.processBuffered(hostInputs[0], data.numSamples, resInPtrs[0], machineSamples);
			if (numInputChannels >= 2 && hostInputs[1]) {
				resInPtrs[1] = resampleBufInR.data();
				resamplerInR.processBuffered(hostInputs[1], data.numSamples, resInPtrs[1], machineSamples);
			} else {
				memcpy(resampleBufInR.data(), resampleBufInL.data(), machineSamples * sizeof(float));
				resInPtrs[1] = resampleBufInR.data();
			}
			inputs = resInPtrs;
		}

		outputs = resOutPtrs;
		processSamples = machineSamples;
	}
#ifdef BUZZVST_64BIT
	// Preserve dry in-place input even if a later Work in the block stalls.
	if (!shouldResample() && machineType == MT_EFFECT && hostInputs && numInputChannels > 0 &&
	    (hostOutputs[0] == hostInputs[0] || (numOutputChannels > 1 && numInputChannels > 1 &&
	                                        hostOutputs[1] == hostInputs[1]))) {
		if ((int)resampleBufOutL.size() < processSamples) {
			resampleBufOutL.resize(processSamples);
			resampleBufOutR.resize(processSamples);
		}
		resOutPtrs[0] = resampleBufOutL.data();
		resOutPtrs[1] = resampleBufOutR.data();
		outputs = resOutPtrs;
	}
#endif

	// Process in chunks, handling tick boundaries and Buzz's 256-sample limit
	int32 samplesRemaining = processSamples;
	int32 offset = 0;

	size_t nextEventIdx = 0;
	int32 nextBypass = 0;
	int32 maxChunk = MAX_BUFFER_LENGTH;
#ifdef BUZZVST_64BIT
	// The host subdivides generator requests into 256-sample machine calls.
	// Keep effects at 256 so each false Work result can pass its own input through.
	if (machineType == MT_GENERATOR) maxChunk = kBridgeMaxSamples;
	// Reserve a quarter block for fallback and scheduling. Tiny callbacks need a
	// scheduling floor. Offline renders use the longer control I/O timeout.
	const auto budget = std::chrono::microseconds(std::clamp<int>(
		(int)(data.numSamples * 750000. / processSetup.sampleRate), 1000, 20000));
	bridge.BeginAudioBlock(data.processMode == kOffline ? BridgeClient::Clock::time_point::max()
	                                                  : started + budget);
#endif
	updateMasterInfo(data.processContext);
	replayReleases();
	while (samplesRemaining > 0) {
		// Give a coincident note-on/off one machine sample of gate, including
		// when that sample was the last one of the previous host block.
		if (pendingNoteOff && !noteOnPending) {
			pendingNoteOff = false;
			writeNoteToParams(NOTE_OFF);
			eventTick = true;
		}

		const bool gridTick = firstTick || samplesUntilNextTick < 1.0;
		if (gridTick || eventTick || offset >= nextBypass ||
		    (nextEventIdx < blockEvents.size() && blockEvents[nextEventIdx].event.sampleOffset <= offset))
			nextBypass = applyParameterChanges(offset);
		while (nextEventIdx < blockEvents.size() && blockEvents[nextEventIdx].event.sampleOffset <= offset)
			eventTick |= applyMidiEvent(blockEvents[nextEventIdx++].event);

		// An immediate MIDI tick must not postpone the next tempo tick.
		if (gridTick || eventTick) {
			if (firstTick) samplesUntilNextTick = 0;
			if (gridTick) samplesUntilNextTick += tickPeriod;
			dispatchTick((int)(gridTick ? samplesUntilNextTick : tickPeriod));
			firstTick = eventTick = noteOnPending = false;
			stateJustRestored = false;
		}

		int32 blockSize = std::min(samplesRemaining, (int32)samplesUntilNextTick);
		blockSize = std::min(blockSize, maxChunk);
		if (pendingNoteOff) blockSize = 1;
		if (nextEventIdx < blockEvents.size())
			blockSize = std::min(blockSize, blockEvents[nextEventIdx].event.sampleOffset - offset);
		blockSize = std::min(blockSize, nextBypass - offset);

		// Set up offset pointers for this chunk
		float* chunkInputs[2] = { nullptr, nullptr };
		float* chunkOutputs[2] = { nullptr, nullptr };

		if (inputs) {
			for (int32 ch = 0; ch < std::min(numInputChannels, (int32)2); ch++) {
				if (inputs[ch]) chunkInputs[ch] = inputs[ch] + offset;
			}
		}
		for (int32 ch = 0; ch < std::min(numOutputChannels, (int32)2); ch++) {
			chunkOutputs[ch] = outputs[ch] + offset;
		}

		// Let subclass handle the actual audio processing
		processAudioBlock(chunkInputs, chunkOutputs,
		                  numInputChannels, numOutputChannels, blockSize);
#ifdef BUZZVST_64BIT
		if (bridge.Failed()) break;
#endif

		offset += blockSize;
		samplesRemaining -= blockSize;
		samplesUntilNextTick -= blockSize;
#ifndef BUZZVST_64BIT
		if (!bBypass) loader.AdvanceAudio(blockSize);
#endif
	}

	// At high host rates some blocks consume no machine samples. Keep
	// pending note ticks until the first sample of the next nonempty block.
	applyParameterChanges(INT32_MAX);
#ifdef BUZZVST_64BIT
	if (bridge.Failed()) nextEventIdx = blockEvents.size();
#endif
	while (nextEventIdx < blockEvents.size())
		eventTick |= applyMidiEvent(blockEvents[nextEventIdx++].event);
#ifdef BUZZVST_64BIT
	bridge.EndAudioBlock();
	if (bridge.Failed()) {
		if (recoveryWork && !recovering.exchange(true)) SubmitThreadpoolWork(recoveryWork);
		fallback();
		return kResultOk;
	}
	if (healthyFramesNeeded > 0) healthyFramesNeeded -= data.numSamples;
	if (!shouldResample() && outputs != hostOutputs) {
		for (int ch = 0; ch < numOutputChannels; ++ch)
			std::copy_n(outputs[ch], data.numSamples, hostOutputs[ch]);
	}
#endif

	// --- Resampling postamble: upsample machine-rate output to host rate ---
	if (shouldResample())
		writeResampledOutput(data, machineSamples, startBypass, bypassStart);

	data.outputs[0].silenceFlags = 0;

	// NOTE: Never call sendMessage() from process() — it deadlocks on some hosts.

	return kResultOk;
}

void BuzzProcessor::writeResampledOutput(ProcessData& data, int machineSamples,
                                         bool startBypass, const ParamCursor& bypassStart)
{
	// Keep conversion history advancing while bypassed. Select dry audio at
	// host offsets so bypass adds neither filtering nor a resampling delay.
	auto& bus = data.outputs[0];
	const int32 count = data.numSamples;
	auto* bypassQueue = bypassStart.queue;
	const bool mixDry = startBypass || bypassQueue;
	// Many generators duplicate one mono signal. While both channels have
	// identical history, convert it only once. At the first stereo block
	// fork the state before consuming any input. Never merge different tails.
	if (sharedOutputHistory && bus.numChannels >= 2 && bus.channelBuffers32[1]) {
		if (!mixDry && std::memcmp(resampleBufOutL.data(), resampleBufOutR.data(),
		                           machineSamples * sizeof(float)) == 0) {
			float** out = bus.channelBuffers32;
			resamplerOutL.process(resampleBufOutL.data(), machineSamples, out[0], count);
			if (out[0] != out[1]) std::copy_n(out[0], count, out[1]);
			return;
		}
		// Output converters use process() and have no buffered input to allocate.
		resamplerOutR = resamplerOutL;
		sharedOutputHistory = false;
	}
	if (mixDry && (int32)resampleBufInL.size() < count) resampleBufInL.resize(count);
	for (int ch = 0; ch < std::min<int32>(2, bus.numChannels); ++ch) {
		float* out = bus.channelBuffers32[ch];
		if (!out) continue;
		auto& converter = ch == 0 ? resamplerOutL : resamplerOutR;
		const auto& input = ch == 0 ? resampleBufOutL : resampleBufOutR;
		float* wet = mixDry ? resampleBufInL.data() : out;
		converter.process(input.data(), machineSamples, wet, count);
		if (!mixDry) continue;

		const float* dry = nullptr;
		if (data.numInputs > 0 && data.inputs[0].numChannels > 0 && data.inputs[0].channelBuffers32)
			dry = data.inputs[0].channelBuffers32[std::min<int32>(ch, data.inputs[0].numChannels - 1)];
		int32 from = 0;
		bool bypass = startBypass;
		auto copyUntil = [&](int32 end) {
			const float* src = bypass ? dry : wet;
			if (!src) std::fill(out + from, out + end, 0.f);
			else if (src != out) std::copy(src + from, src + end, out + from);
			from = end;
		};
		if (bypassQueue) {
			for (int32 i = bypassStart.index, n = bypassQueue->getPointCount(); i < n; ++i) {
				int32 offset;
				ParamValue value;
				if (bypassQueue->getPoint(i, offset, value) != kResultTrue) continue;
				copyUntil(std::clamp(offset, from, count));
				bypass = value > 0.5;
			}
		}
		copyUntil(count);
	}
}

void BuzzProcessor::dispatchTick(int samplesPerTick)
{
#ifdef BUZZVST_64BIT
	// Build tick params for bridge
	tickParams.clear();
	for (int i = 0; i < (int)currentGlobalValues.size(); i++) {
		if (i < (int)globalParamChanged.size() && globalParamChanged[i]) {
			BridgeTickParam tp = {i, currentGlobalValues[i]};
			tickParams.push_back(tp);
			globalParamChanged[i] = false;
		} else if (firstTick && (bridgeParamInfos[i].flags & MPF_STATE)) {
			BridgeTickParam tp = {i, currentGlobalValues[i]};
			tickParams.push_back(tp);
		}
	}
	for (int t = 0; t < numTracks && t < (int)currentTrackValues.size(); t++) {
		auto& tv = currentTrackValues[t];
		auto& tp = trackParamChanged[t];
		for (int i = 0; i < (int)tv.size(); i++) {
			if (i < (int)tp.size() && tp[i]) {
				BridgeTickParam btp = {1000 + t * (int)numTrackParams + i, tv[i]};
				tickParams.push_back(btp);
				tp[i] = false;
			} else if (firstTick && (bridgeParamInfos[bridgeNumGlobalParams + i].flags & MPF_STATE)) {
				BridgeTickParam btp = {1000 + t * (int)numTrackParams + i, tv[i]};
				tickParams.push_back(btp);
			}
		}
	}
	BridgeTickParam sentinel = {-1, samplesPerTick};
	tickParams.push_back(sentinel);
	bridge.Tick(tickParams);
#else
	// Direct 32-bit tick
	auto* machine = loader.GetMachine();
	auto* layout = loader.GetParamLayout();
	auto* info = loader.GetInfo();

	if (machine && machine->GlobalVals && layout) {
		layout->WriteAllNoValues(machine->GlobalVals);

		auto& globalSlots = layout->GetGlobalSlots();
		for (int i = 0; i < (int)globalSlots.size(); i++) {
			if (i < (int)globalParamChanged.size() && globalParamChanged[i]) {
				layout->WriteGlobalParam(machine->GlobalVals, i, currentGlobalValues[i]);
				globalParamChanged[i] = false;
			} else if (firstTick && (globalSlots[i].param->Flags & MPF_STATE)) {
				layout->WriteGlobalParam(machine->GlobalVals, i, currentGlobalValues[i]);
			}
		}
	}

	if (machine && machine->TrackVals && layout && info && info->numTrackParameters > 0 && numTracks > 0) {
		layout->WriteTrackAllNoValues(machine->TrackVals, numTracks);

		auto& trackSlots = layout->GetTrackSlots();
		for (int t = 0; t < numTracks && t < (int)currentTrackValues.size(); t++) {
			auto& tv = currentTrackValues[t];
			auto& tp = trackParamChanged[t];
			for (int i = 0; i < (int)trackSlots.size() && i < (int)tv.size(); i++) {
				if (tp[i]) {
					layout->WriteTrackParam(machine->TrackVals, t, i, tv[i]);
					tp[i] = false;
				} else if (firstTick && (trackSlots[i].param->Flags & MPF_STATE)) {
					layout->WriteTrackParam(machine->TrackVals, t, i, tv[i]);
				}
			}
		}
	}

	loader.BeginTick(samplesPerTick);
	if (machine) {
		SEH_Call([&]() { machine->Tick(); });
	}
#endif
}

BuzzProcessor::ParamCursor BuzzProcessor::processParameterChanges(IParameterChanges* changes)
{
	automation.clear();
	ParamCursor bypassStart{};
	if (!changes) return bypassStart;
	for (int32 i = 0, n = changes->getParameterCount(); i < n; ++i) {
		auto* queue = changes->getParameterData(i);
		if (!queue) continue;
		for (int32 j = 0, count = queue->getPointCount(); j < count; ++j) {
			ParamCursor cursor{queue, queue->getParameterId(), j};
			if (queue->getPoint(j, cursor.offset, cursor.value) != kResultTrue) break;
			// After a restore, reject stale defaults before rate conversion.
			// A later host point can also map to machine sample zero.
			if (stateJustRestored && cursor.offset <= 0) continue;
			cursor.offset = computeMachineSamples(std::clamp<int32>(cursor.offset, 0, 65536));
			if (cursor.id == kBypassParamID) bypassStart = cursor;
			automation.push_back(cursor);
			break;
		}
	}
	return bypassStart;
}

int32 BuzzProcessor::applyParameterChanges(int32 offset)
{
	// Buzz parameters are consumed at Tick. Apply the last point due at
	// this boundary, never a future point. Only bypass needs a Work split.
	int32 nextBypass = INT32_MAX;
	for (auto& cursor : automation) {
		if (!cursor.queue) continue;
		if (cursor.offset <= offset) {
			ParamValue value;
			do {
				value = cursor.value;
				if (++cursor.index >= cursor.queue->getPointCount() ||
				    cursor.queue->getPoint(cursor.index, cursor.offset, cursor.value) != kResultTrue) {
					cursor.queue = nullptr;
					break;
				}
				cursor.offset = computeMachineSamples(std::clamp<int32>(cursor.offset, 0, 65536));
			} while (cursor.offset <= offset);
			setParameter(cursor.id, value);
		}
		if (cursor.queue && cursor.id == kBypassParamID)
			nextBypass = std::min(nextBypass, cursor.offset);
	}
	return nextBypass;
}

void BuzzProcessor::setParameter(ParamID id, ParamValue value)
{
	if (id == kBypassParamID) {
		bBypass = (value > 0.5);
		return;
	}

	if (!machineReady) return;

	int numGlobal = (int)currentGlobalValues.size();

	// Check if it's a global parameter
	if (id >= kBuzzGlobalParamBase && id < kBuzzGlobalParamBase + numGlobal) {
		int slotIdx = id - kBuzzGlobalParamBase;
#ifdef BUZZVST_64BIT
		if (slotIdx < (int)bridgeParamInfos.size()) {
			auto& pi = bridgeParamInfos[slotIdx];
			int range = pi.maxValue - pi.minValue;
			int buzzVal = (range > 0) ? pi.minValue + (int)(value * range + 0.5) : pi.minValue;
			if (buzzVal < pi.minValue) buzzVal = pi.minValue;
			if (buzzVal > pi.maxValue) buzzVal = pi.maxValue;
			currentGlobalValues[slotIdx] = buzzVal;
			globalParamChanged[slotIdx] = true;
		}
#else
		auto* layout = loader.GetParamLayout();
		auto& globalSlots = layout->GetGlobalSlots();
		if (slotIdx < (int)globalSlots.size()) {
			int buzzVal = ParameterMapping::NormalizedToBuzz(value, globalSlots[slotIdx].param);
			currentGlobalValues[slotIdx] = buzzVal;
			globalParamChanged[slotIdx] = true;
		}
#endif
	}
	// Check if it's a track parameter (decode track index from ID)
	else if (id >= kBuzzTrackParamBase) {
		int trackOffset = id - kBuzzTrackParamBase;
		int trackIdx = trackOffset / kTrackParamStride;
		int slotIdx = trackOffset % kTrackParamStride;
		if (trackIdx >= 0 && trackIdx < numTracks &&
		    slotIdx >= 0 && slotIdx < numTrackParams) {
#ifdef BUZZVST_64BIT
			int piIdx = numGlobal + slotIdx;
			if (piIdx < (int)bridgeParamInfos.size()) {
				auto& pi = bridgeParamInfos[piIdx];
				int range = pi.maxValue - pi.minValue;
				int buzzVal = (range > 0) ? pi.minValue + (int)(value * range + 0.5) : pi.minValue;
				if (buzzVal < pi.minValue) buzzVal = pi.minValue;
				if (buzzVal > pi.maxValue) buzzVal = pi.maxValue;
				currentTrackValues[trackIdx][slotIdx] = buzzVal;
				trackParamChanged[trackIdx][slotIdx] = true;
			}
#else
			auto* layout = loader.GetParamLayout();
			auto& trackSlots = layout->GetTrackSlots();
			if (slotIdx < (int)trackSlots.size()) {
				int buzzVal = ParameterMapping::NormalizedToBuzz(value, trackSlots[slotIdx].param);
				currentTrackValues[trackIdx][slotIdx] = buzzVal;
				trackParamChanged[trackIdx][slotIdx] = true;
			}
#endif
		}
	}
}

// Convert MIDI note number (0-127) to Buzz note format.
// Buzz: (octave << 4) | note, where note = 1-12, octave = 0-9.
static int MidiNoteToBuzz(int midiNote)
{
	if (midiNote < 0) midiNote = 0;
	if (midiNote > 127) midiNote = 127;
	int octave = midiNote / 12;
	int note = (midiNote % 12) + 1;
	if (octave > 9) octave = 9;
	return (octave << 4) | note;
}

// Check if a parameter name suggests it's a volume/velocity control.
static bool IsVelocityParam(const CMachineParameter* p)
{
	if (!p || !p->Name) return false;
	if (p->Type != pt_byte) return false;

	// Check common Buzz naming conventions
	const char* name = p->Name;
	for (const char* keyword : {"olum", "eloc", "Amp", "amp", "vel", "Vol", "vol", "Vel"}) {
		if (strstr(name, keyword)) return true;
	}
	return false;
}

// Find the velocity/volume parameter index associated with a note parameter.
// Returns -1 if not found.  Strategy:
//   1. The byte param immediately after the note (standard Buzz convention: Note, Volume)
//   2. Fallback: any byte param whose name suggests volume/velocity
static int FindVelocitySlot(const std::vector<ParamSlot>& slots, int noteSlotIndex)
{
	// Primary: adjacent byte param (standard Buzz track layout is Note then Volume)
	int next = noteSlotIndex + 1;
	if (next < (int)slots.size() && slots[next].param->Type == pt_byte) {
		return next;
	}

	// Fallback: scan for a named velocity/volume param
	for (int j = 0; j < (int)slots.size(); j++) {
		if (j == noteSlotIndex) continue;
		if (IsVelocityParam(slots[j].param)) return j;
	}

	return -1;
}

// Write a Buzz note value into the first pt_note parameter found in global and track slots.
// If velocity >= 0, also write it to the volume/velocity param following the note.
void BuzzProcessor::writeNoteToParams(int buzzNote, int velocity)
{
#ifdef BUZZVST_64BIT
	// 64-bit mode: use cached slot indices from bridgeParamInfos
	if (bridgeGlobalNoteSlot >= 0 && bridgeGlobalNoteSlot < (int)currentGlobalValues.size()) {
		currentGlobalValues[bridgeGlobalNoteSlot] = buzzNote;
		globalParamChanged[bridgeGlobalNoteSlot] = true;

		if (velocity >= 0 && buzzNote != NOTE_OFF && bridgeGlobalVelSlot >= 0 &&
		    bridgeGlobalVelSlot < (int)currentGlobalValues.size()) {
			auto& vp = bridgeParamInfos[bridgeGlobalVelSlot];
			int buzzVel = vp.minValue +
				(int)((float)velocity / 127.0f * (float)(vp.maxValue - vp.minValue) + 0.5f);
			if (buzzVel < vp.minValue) buzzVel = vp.minValue;
			if (buzzVel > vp.maxValue) buzzVel = vp.maxValue;
			currentGlobalValues[bridgeGlobalVelSlot] = buzzVel;
			globalParamChanged[bridgeGlobalVelSlot] = true;
		}
	}

	if (bridgeTrackNoteSlot >= 0 && numTracks > 0 && !currentTrackValues.empty()) {
		auto& tv = currentTrackValues[0];
		auto& tp = trackParamChanged[0];
		if (bridgeTrackNoteSlot < (int)tv.size()) {
			tv[bridgeTrackNoteSlot] = buzzNote;
			tp[bridgeTrackNoteSlot] = true;

			if (velocity >= 0 && buzzNote != NOTE_OFF && bridgeTrackVelSlot >= 0 &&
			    bridgeTrackVelSlot < (int)tv.size()) {
				auto& vp = bridgeParamInfos[bridgeNumGlobalParams + bridgeTrackVelSlot];
				int buzzVel = vp.minValue +
					(int)((float)velocity / 127.0f * (float)(vp.maxValue - vp.minValue) + 0.5f);
				if (buzzVel < vp.minValue) buzzVel = vp.minValue;
				if (buzzVel > vp.maxValue) buzzVel = vp.maxValue;
				tv[bridgeTrackVelSlot] = buzzVel;
				tp[bridgeTrackVelSlot] = true;
			}
		}
	}
	// Fallback: for machines without pt_note, use pt_switch trigger
	else if (bridgeTrackTrigSlot >= 0 && numTracks > 0 && !currentTrackValues.empty()) {
		auto& tv = currentTrackValues[0];
		auto& tp = trackParamChanged[0];
		if (bridgeTrackTrigSlot < (int)tv.size()) {
			if (buzzNote != NOTE_OFF && buzzNote != NOTE_NO) {
				tv[bridgeTrackTrigSlot] = 1;
				tp[bridgeTrackTrigSlot] = true;
			}
		}
	}
	// Fallback: non-state global byte param as velocity trigger (ld clap pattern)
	if (bridgeGlobalTrigSlot >= 0 && bridgeGlobalTrigSlot < (int)currentGlobalValues.size()) {
		if (buzzNote != NOTE_OFF && buzzNote != NOTE_NO) {
			auto& pi = bridgeParamInfos[bridgeGlobalTrigSlot];
			int trigVal = pi.maxValue; // default to max for full velocity
			if (velocity >= 0) {
				trigVal = pi.minValue +
					(int)((float)velocity / 127.0f * (float)(pi.maxValue - pi.minValue) + 0.5f);
				if (trigVal < pi.minValue) trigVal = pi.minValue;
				if (trigVal > pi.maxValue) trigVal = pi.maxValue;
			}
			currentGlobalValues[bridgeGlobalTrigSlot] = trigVal;
			globalParamChanged[bridgeGlobalTrigSlot] = true;
		}
	}

#else
	auto* layout = loader.GetParamLayout();

	// Global params
	auto& gSlots = layout->GetGlobalSlots();
	bool foundGlobalNote = false;
	for (int j = 0; j < (int)gSlots.size(); j++) {
		if (gSlots[j].param->Type == pt_note) {
			currentGlobalValues[j] = buzzNote;
			globalParamChanged[j] = true;
			foundGlobalNote = true;

			// Route velocity to the associated volume param
			if (velocity >= 0 && buzzNote != NOTE_OFF) {
				int velSlot = FindVelocitySlot(gSlots, j);
				if (velSlot >= 0) {
					const CMachineParameter* vp = gSlots[velSlot].param;
					int buzzVel = vp->MinValue +
						(int)((float)velocity / 127.0f * (float)(vp->MaxValue - vp->MinValue) + 0.5f);
					if (buzzVel < vp->MinValue) buzzVel = vp->MinValue;
					if (buzzVel > vp->MaxValue) buzzVel = vp->MaxValue;
					currentGlobalValues[velSlot] = buzzVel;
					globalParamChanged[velSlot] = true;
				}
			}
			break;
		}
	}

	// Track params — write to track 0 (MIDI note routing to other tracks is future work)
	auto& tSlots = layout->GetTrackSlots();
	if (numTracks > 0 && !currentTrackValues.empty()) {
		auto& tv = currentTrackValues[0];
		auto& tp = trackParamChanged[0];
		bool foundNote = false;
		for (int j = 0; j < (int)tSlots.size() && j < (int)tv.size(); j++) {
			if (tSlots[j].param->Type == pt_note) {
				tv[j] = buzzNote;
				tp[j] = true;
				foundNote = true;

				if (velocity >= 0 && buzzNote != NOTE_OFF) {
					int velSlot = FindVelocitySlot(tSlots, j);
					if (velSlot >= 0 && velSlot < (int)tv.size()) {
						const CMachineParameter* vp = tSlots[velSlot].param;
						int buzzVel = vp->MinValue +
							(int)((float)velocity / 127.0f * (float)(vp->MaxValue - vp->MinValue) + 0.5f);
						if (buzzVel < vp->MinValue) buzzVel = vp->MinValue;
						if (buzzVel > vp->MaxValue) buzzVel = vp->MaxValue;
						tv[velSlot] = buzzVel;
						tp[velSlot] = true;
					}
				}
				break;
			}
		}
		// Fallback: for machines without pt_note, use pt_switch trigger
		if (!foundNote && buzzNote != NOTE_OFF && buzzNote != NOTE_NO) {
			for (int j = 0; j < (int)tSlots.size() && j < (int)tv.size(); j++) {
				if (tSlots[j].param->Type == pt_switch &&
				    tSlots[j].param->MinValue == 1 && tSlots[j].param->MaxValue == 1) {
					tv[j] = 1;
					tp[j] = true;
					break;
				}
			}
		}
	}
	// Global fallback: non-state byte param as velocity trigger (ld clap pattern)
	if (!foundGlobalNote && buzzNote != NOTE_OFF && buzzNote != NOTE_NO) {
		for (int j = 0; j < (int)gSlots.size() && j < (int)currentGlobalValues.size(); j++) {
			if ((gSlots[j].param->Type == pt_byte || gSlots[j].param->Type == pt_word) &&
			    !(gSlots[j].param->Flags & MPF_STATE)) {
				const CMachineParameter* vp = gSlots[j].param;
				int trigVal = vp->MaxValue;
				if (velocity >= 0) {
					trigVal = vp->MinValue +
						(int)((float)velocity / 127.0f * (float)(vp->MaxValue - vp->MinValue) + 0.5f);
					if (trigVal < vp->MinValue) trigVal = vp->MinValue;
					if (trigVal > vp->MaxValue) trigVal = vp->MaxValue;
				}
				currentGlobalValues[j] = trigVal;
				globalParamChanged[j] = true;
				break;
			}
		}
	}
#endif
}

void BuzzProcessor::rememberReleases(IEventList* events)
{
	if (!events) return;
	for (int32 i = 0, n = events->getEventCount(); i < n; ++i) {
		Event event{};
		if (events->getEvent(i, event) != kResultOk || event.type != Event::kNoteOffEvent) continue;
		const auto& off = event.noteOff;
		if (off.channel >= 0 && off.channel < 16 && off.pitch >= 0 && off.pitch < 128)
			missedReleases.set(off.channel * 128 + off.pitch);
	}
}

void BuzzProcessor::replayReleases()
{
	if (missedReleases.none()) return;
	// The old machine may have been replaced during the edit.
	if (!firstTick) {
		for (int key = 0; key < (int)missedReleases.size(); ++key) {
			if (!missedReleases[key]) continue;
			Event event{};
			event.type = Event::kNoteOffEvent;
			event.noteOff.channel = (int16)(key / 128);
			event.noteOff.pitch = (int16)(key % 128);
			eventTick |= applyMidiEvent(event);
		}
	}
	missedReleases.reset();
}

void BuzzProcessor::collectMidiEvents(IEventList* events)
{
	blockEvents.clear();
	if (!machineReady || !events) return;

	const int32 numEvents = events->getEventCount();
	bool sorted = true;
	for (int32 i = 0; i < numEvents; ++i) {
		Event event{};
		if (events->getEvent(i, event) != kResultOk) continue;
		if (event.type != Event::kNoteOnEvent && event.type != Event::kNoteOffEvent &&
		    event.type != Event::kPolyPressureEvent && event.type != Event::kLegacyMIDICCOutEvent)
			continue;
		if (!blockEvents.empty() && event.sampleOffset < blockEvents.back().event.sampleOffset)
			sorted = false;
		blockEvents.push_back({event, i});
	}
	// Keep host order for ties without stable_sort's temporary allocation.
	if (!sorted) {
		std::sort(blockEvents.begin(), blockEvents.end(), [](const ScheduledEvent& a, const ScheduledEvent& b) {
			if (a.event.sampleOffset == b.event.sampleOffset) return a.order < b.order;
			return a.event.sampleOffset < b.event.sampleOffset;
		});
	}
	for (auto& item : blockEvents)
		item.event.sampleOffset = computeMachineSamples(std::clamp<int32>(item.event.sampleOffset, 0, 65536));
}

bool BuzzProcessor::applyMidiEvent(const Event& event)
{
	switch (event.type) {
		case Event::kNoteOnEvent: {
			int midiNote = event.noteOn.pitch;
			int velocity = (int)(event.noteOn.velocity * 127.0f + 0.5f);
			if (velocity < 0) velocity = 0;
			if (velocity > 127) velocity = 127;

			noteOnPending = true;
			pendingNoteOff = false;
			writeNoteToParams(MidiNoteToBuzz(midiNote), velocity);

#ifdef BUZZVST_64BIT
			bridge.SendMidiNote(event.noteOn.channel, midiNote, velocity);
#else
			if (auto* machine = loader.GetMachine()) {
				SEH_Call([&]() { machine->MidiNote(event.noteOn.channel, midiNote, velocity); });
			}
#endif
			return true;
		}

		case Event::kNoteOffEvent: {
			// Only the single Buzz track slot needs deferral. Always deliver
			// every MIDI release, even if two events share a machine sample.
			if (noteOnPending)
				pendingNoteOff = true;
			else
				writeNoteToParams(NOTE_OFF);
#ifdef BUZZVST_64BIT
			bridge.SendMidiNote(event.noteOff.channel, event.noteOff.pitch, 0);
#else
			if (auto* machine = loader.GetMachine()) {
				SEH_Call([&]() { machine->MidiNote(event.noteOff.channel, event.noteOff.pitch, 0); });
			}
#endif
			return true;
		}

		case Event::kPolyPressureEvent: {
			int pressure = (int)(event.polyPressure.pressure * 127.0f + 0.5f);
			if (pressure < 0) pressure = 0;
			if (pressure > 127) pressure = 127;
#ifdef BUZZVST_64BIT
			bridge.SendMidiCC(kAfterTouch, event.polyPressure.channel, pressure);
#else
			if (auto* machineEx = loader.GetMachineEx()) {
				SEH_Call([&]() {
					machineEx->MidiControlChange(kAfterTouch, event.polyPressure.channel, pressure);
				});
			}
#endif
			return false;
		}

		case Event::kLegacyMIDICCOutEvent: {
			int ctrl = event.midiCCOut.controlNumber;
			int channel = event.midiCCOut.channel;
			int value = event.midiCCOut.value;
#ifdef BUZZVST_64BIT
			bridge.SendMidiCC(ctrl, channel, value);
#else
			if (auto* machineEx = loader.GetMachineEx()) {
				if (ctrl < 128 || ctrl == kPitchBend || ctrl == kAfterTouch) {
					SEH_Call([&]() { machineEx->MidiControlChange(ctrl, channel, value); });
				}
			}
#endif
			return false;
		}

		default:
			return false;
	}
}

void BuzzProcessor::resetTiming()
{
	firstTick = true;
	samplesUntilNextTick = 0;
	tempo = 0; // invalidate cached master information after reload
	eventTick = noteOnPending = pendingNoteOff = false;
}

void BuzzProcessor::updateMasterInfo(ProcessContext* ctx)
{
	double bpm = tempo > 0 ? tempo : 125.0;
	if (ctx && (ctx->state & ProcessContext::kTempoValid) && std::isfinite(ctx->tempo))
		bpm = ctx->tempo < 16.0 ? 125.0 : std::min(ctx->tempo, 500.0);
	if (bpm == tempo) return;

	const double rate = shouldResample() ? kBuzzMachineRate : processSetup.sampleRate;
	const double period = (60.0 * rate) / (bpm * 4);
	// Preserve the remaining fraction of the beat through tempo changes.
	samplesUntilNextTick *= period / tickPeriod;
	tickPeriod = period;
#ifdef BUZZVST_64BIT
	// Buzz's BPM field is integral. The tick payload carries the precise
	// scheduled duration, including changes within the same integer BPM.
	if ((int)bpm != (int)tempo)
		bridge.SetMasterInfo((int)bpm, (int)rate, 4);
#else
	loader.UpdateMasterInfo(bpm, rate, 4);
#endif
	tempo = bpm;
}

#ifdef BUZZVST_64BIT

void BuzzProcessor::stopRecovery()
{
	if (!recoveryWork) return;
	bridge.InterruptControlWaits();
	{
		std::lock_guard<std::recursive_mutex> lock(machineMutex);
		machineReady = false;
	}
	// Never wait for the worker while holding machineMutex.
	WaitForThreadpoolWorkCallbacks(recoveryWork, TRUE);
	CloseThreadpoolWork(recoveryWork);
	bridge.ResumeControlWaits();
	recoveryWork = nullptr;
	recovering = false;
}

void BuzzProcessor::recoverBridge()
{
	std::lock_guard<std::recursive_mutex> lock(machineMutex);
	// A control-side reload may have replaced the failed session already.
	if (bridge.Failed() && machineReady) {
		machineReady = restoreBridge();
		if (!machineReady) bridge.Stop();
	}
	recovering = false;
}

bool BuzzProcessor::restoreBridge()
{
	const int bpm = tempo > 0 ? (int)tempo : 125;
	if (bridge.DrainLateBlock()) {
		// The master update might have been in an unsent batch.
		if (!bridge.SetMasterInfo(bpm, (int)kBuzzMachineRate, 4)) return false;
	} else {
		// A machine that hangs immediately on every load must not create
		// an unbounded process restart loop. A manual load always rearms it.
		if (healthyFramesNeeded > 0 || !bridge.Start(bridgeHostPath) ||
		    !bridge.LoadDll(activeBridgeDll) ||
		    !bridge.SetMasterInfo(bpm, (int)kBuzzMachineRate, 4) ||
		    !bridge.InitMachine() || !bridge.SetNumTracks(numTracks)) return false;
		for (const auto& wave : loadedWavePaths)
			if (!bridge.LoadWave(wave.slotIndex, wave.filePath)) return false;
		healthyFramesNeeded = (int)processSetup.sampleRate;
	}

	// The first tick sends the cached MPF_STATE values. Never replay
	// transient triggers, active notes or converter tails from the old DLL.
	std::fill(globalParamChanged.begin(), globalParamChanged.end(), false);
	for (auto& row : trackParamChanged) std::fill(row.begin(), row.end(), false);
	const double savedTempo = tempo;
	resetTiming();
	tempo = savedTempo;
	updateResamplers();
	return true;
}

bool BuzzProcessor::ensureBridgeRunning()
{
	if (bridge.IsRunning()) return true;

	// Find the bridge host exe next to the VST3 plugin DLL.
	if (bridgeHostPath.empty()) {
		char modulePath[MAX_PATH] = {};

		// Locate our own DLL module. We use GetModuleHandleExA with a
		// pointer to a global variable defined in this translation unit.
		// This is guaranteed to be in our DLL's data section.
		static volatile int sBridgeModuleMarker = 42;
		HMODULE hMod = nullptr;
		GetModuleHandleExA(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			(LPCSTR)&sBridgeModuleMarker, &hMod);
		if (hMod) {
			GetModuleFileNameA(hMod, modulePath, MAX_PATH);
		}
		std::string dir = modulePath;
		auto pos = dir.find_last_of("\\/");
		if (pos != std::string::npos) dir = dir.substr(0, pos);
		bridgeHostPath = dir + "\\BuzzBridgeHost32.exe";

		char msg[512];
		snprintf(msg, sizeof(msg), "[BuzzBridge64] Plugin module: %s\n", modulePath);
		OutputDebugStringA(msg);
		snprintf(msg, sizeof(msg), "[BuzzBridge64] Looking for bridge host: %s\n", bridgeHostPath.c_str());
		OutputDebugStringA(msg);

		DWORD attrs = GetFileAttributesA(bridgeHostPath.c_str());
		if (attrs == INVALID_FILE_ATTRIBUTES) {
			OutputDebugStringA("[BuzzBridge64] ERROR: BuzzBridgeHost32.exe NOT FOUND at that path!\n");
		} else {
			OutputDebugStringA("[BuzzBridge64] BuzzBridgeHost32.exe found OK\n");
		}
	}

	return bridge.Start(bridgeHostPath);
}

bool BuzzProcessor::loadBuzzMachine(const std::string& path, std::string* error)
{
	machineReady = false;
	activeBridgeDll.clear();
	if (path.empty()) return false;
	if (!recoveryWork) {
		recoveryWork = CreateThreadpoolWork([](PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) {
			static_cast<BuzzProcessor*>(context)->recoverBridge();
		}, this, nullptr);
		if (!recoveryWork) return false;
	}

	if (!ensureBridgeRunning()) {
		OutputDebugStringA("[BuzzBridge] loadBuzzMachine: ensureBridgeRunning failed\n");
		return false;
	}

	bridge.Unload();

	if (!bridge.LoadDll(path)) {
		OutputDebugStringA("[BuzzBridge] loadBuzzMachine: LoadDll failed\n");
		return false;
	}

	updateResamplers();
	// Always init at 44100 when resampling — all Buzz machines expect this rate.
	double machineRate = shouldResample() ? kBuzzMachineRate : processSetup.sampleRate;
	bridge.SetMasterInfo(125, (int)machineRate, 4);

	if (!bridge.InitMachine()) {
		OutputDebugStringA("[BuzzBridge] loadBuzzMachine: InitMachine failed\n");
		bridge.Unload();
		return false;
	}

	// Get machine info from the bridge
	BridgeMachineInfo bmi = {};
	std::vector<BridgeParamInfo> paramInfos;
	if (!bridge.GetMachineInfo(bmi, paramInfos)) {
		OutputDebugStringA("[BuzzBridge] loadBuzzMachine: GetMachineInfo failed\n");
		bridge.Unload();
		return false;
	}
	bridgeParamInfos = paramInfos; // cache for sending to controller
	bridgeMachineName = bmi.name;

	if (!acceptsMachineType(bmi.type)) {
		char dbg[128];
		snprintf(dbg, sizeof(dbg), "[BuzzBridge] loadBuzzMachine: machine type %d not accepted\n", bmi.type);
		OutputDebugStringA(dbg);

		if (error) {
			*error = (bmi.type == MT_EFFECT)
				? "This is an Effect machine. Load it in the BuzzBridge Effect plugin."
				: "This is a Generator machine. Load it in the BuzzBridge Generator plugin.";
		}

		bridge.Unload();
		return false;
	}

	machineType = bmi.type;
	machineFlags = bmi.flags;

	// Initialize parameter value arrays from bridge info
	int numGlobal = bmi.numGlobalParams;
	numTrackParams = bmi.numTrackParams;
	machineMinTracks = bmi.minTracks;
	machineMaxTracks = bmi.maxTracks;
	numTracks = std::max(1, machineMinTracks);

	currentGlobalValues.resize(numGlobal);
	globalParamChanged.resize(numGlobal, true);

	for (int i = 0; i < numGlobal; i++) {
		auto& pi = paramInfos[i];
		if (pi.flags & MPF_STATE) {
			currentGlobalValues[i] = pi.defValue;
		} else {
			currentGlobalValues[i] = pi.noValue;
		}
	}

	currentTrackValues.resize(numTracks);
	trackParamChanged.resize(numTracks);
	for (int t = 0; t < numTracks; t++) {
		currentTrackValues[t].resize(numTrackParams);
		trackParamChanged[t].resize(numTrackParams, true);
		for (int i = 0; i < numTrackParams; i++) {
			auto& pi = paramInfos[numGlobal + i];
			if (pi.flags & MPF_STATE) {
				currentTrackValues[t][i] = pi.defValue;
			} else {
				currentTrackValues[t][i] = pi.noValue;
			}
		}
	}

	// Cache note/velocity slot indices for writeNoteToParams
	bridgeNumGlobalParams = numGlobal;
	bridgeGlobalNoteSlot = -1;
	bridgeGlobalVelSlot = -1;
	bridgeGlobalTrigSlot = -1;
	bridgeTrackNoteSlot = -1;
	bridgeTrackVelSlot = -1;
	bridgeTrackTrigSlot = -1;

	for (int i = 0; i < numGlobal; i++) {
		if (paramInfos[i].type == pt_note) {
			bridgeGlobalNoteSlot = i;
			if (i + 1 < numGlobal && paramInfos[i + 1].type == pt_byte) {
				bridgeGlobalVelSlot = i + 1;
			}
			break;
		}
	}
	for (int i = 0; i < numTrackParams; i++) {
		if (paramInfos[numGlobal + i].type == pt_note) {
			bridgeTrackNoteSlot = i;
			if (i + 1 < numTrackParams && paramInfos[numGlobal + i + 1].type == pt_byte) {
				bridgeTrackVelSlot = i + 1;
			}
			break;
		}
	}
	// If no pt_note found anywhere, look for trigger fallbacks
	if (bridgeTrackNoteSlot < 0 && bridgeGlobalNoteSlot < 0) {
		// Track: pt_switch trigger (ErsBlipp pattern)
		for (int i = 0; i < numTrackParams; i++) {
			auto& pi = paramInfos[numGlobal + i];
			if (pi.type == pt_switch && pi.minValue == 1 && pi.maxValue == 1) {
				bridgeTrackTrigSlot = i;
				break;
			}
		}
		// Global: non-state byte param as velocity trigger (ld clap pattern)
		// First non-state byte/word param acts as the trigger
		if (bridgeTrackTrigSlot < 0) {
			for (int i = 0; i < numGlobal; i++) {
				auto& pi = paramInfos[i];
				if ((pi.type == pt_byte || pi.type == pt_word) && !(pi.flags & MPF_STATE)) {
					bridgeGlobalTrigSlot = i;
					break;
				}
			}
		}
	}

	{
		char dbg[256];
		snprintf(dbg, sizeof(dbg), "[BuzzBridge] Note slots: gNote=%d gVel=%d tNote=%d tVel=%d tTrig=%d\n",
			bridgeGlobalNoteSlot, bridgeGlobalVelSlot, bridgeTrackNoteSlot, bridgeTrackVelSlot, bridgeTrackTrigSlot);
		OutputDebugStringA(dbg);

		// Dump all params for debugging sample-based machines
		for (int i = 0; i < (int)paramInfos.size(); i++) {
			auto& pi = paramInfos[i];
			const char* group = (i < numGlobal) ? "G" : "T";
			int idx = (i < numGlobal) ? i : i - numGlobal;
			snprintf(dbg, sizeof(dbg), "[BuzzBridge] Param %s[%d] '%s': type=%d min=%d max=%d noVal=%d def=%d\n",
				group, idx, pi.name, pi.type, pi.minValue, pi.maxValue, pi.noValue, pi.defValue);
			OutputDebugStringA(dbg);
		}
	}

	// Fetch value descriptions NOW, while we have exclusive access to the
	// bridge pipe (machineReady is still false so the audio thread won't
	// touch the bridge). sendMachineLoadedToController runs later on the
	// message thread and used to call bridge.DescribeValue hundreds of
	// times over the pipe while the audio thread was concurrently calling
	// bridge.Work — classic pipe-corruption race. Rout 909 has dozens of
	// byte params with range 63, so the load-complete poll triggered
	// ~1000 DescribeValue calls interleaved with Work, the bridge saw a
	// garbled protocol, and every subsequent Work failed (and the host
	// crashed after enough failures).
	bridgeValueDescriptions.clear();
	bridgeValueDescriptions.resize(paramInfos.size());
	for (int p = 0; p < (int)paramInfos.size(); p++) {
		auto& pi = paramInfos[p];
		int range = pi.maxValue - pi.minValue;
		if (range <= 0 || range > 64) continue;
		auto& slot = bridgeValueDescriptions[p];
		slot.resize(range + 1);
		bool hasAny = false;
		for (int v = pi.minValue; v <= pi.maxValue; v++) {
			std::string d = bridge.DescribeValue(p, v);
			if (!d.empty()) { slot[v - pi.minValue] = std::move(d); hasAny = true; }
		}
		if (!hasAny) slot.clear();
	}

	tickParams.reserve(numGlobal + std::max(numTracks, (int)kMaxTracks) * numTrackParams + 1);
	if (!bridge.IsRunning()) return false;
	activeBridgeDll = path;
	healthyFramesNeeded = 0;
	resetTiming();
	machineReady = true;
	return true;
}

#else // 32-bit direct mode

bool BuzzProcessor::loadBuzzMachine(const std::string& path, std::string* error)
{
	machineReady = false;

	if (path.empty()) {
		OutputDebugStringA("[BuzzBridge] loadBuzzMachine: empty path\n");
		return false;
	}

	OutputDebugStringA("[BuzzBridge] loadBuzzMachine: ");
	OutputDebugStringA(path.c_str());
	OutputDebugStringA("\n");

	if (!loader.Load(path.c_str())) {
		OutputDebugStringA("[BuzzBridge] loader.Load() failed\n");
		return false;
	}

	const CMachineInfo* info = loader.GetInfo();
	if (!info) {
		OutputDebugStringA("[BuzzBridge] GetInfo returned null\n");
		loader.Unload();
		return false;
	}
	if (!acceptsMachineType(info->Type)) {
		char msg[128];
		snprintf(msg, sizeof(msg), "[BuzzBridge] Machine type %d not accepted\n", info->Type);
		OutputDebugStringA(msg);
		loader.Unload();
		return false;
	}

	machineType = info->Type;
	machineFlags = info->Flags;

	updateResamplers();
	double machineRate = shouldResample() ? kBuzzMachineRate : processSetup.sampleRate;
	loader.UpdateMasterInfo(125.0, machineRate);

	if (!loader.InitMachine()) {
		loader.Unload();
		return false;
	}

	auto* layout = loader.GetParamLayout();
	auto& gSlots = layout->GetGlobalSlots();
	auto& tSlots = layout->GetTrackSlots();
	auto* minfo = loader.GetInfo();

	// Store track limits from machine info
	machineMinTracks = minfo ? minfo->minTracks : 0;
	machineMaxTracks = minfo ? minfo->maxTracks : 0;
	numTrackParams = (int)tSlots.size();
	numTracks = std::max(1, machineMinTracks);

	currentGlobalValues.resize(gSlots.size());
	globalParamChanged.resize(gSlots.size(), true);

	for (int i = 0; i < (int)gSlots.size(); i++) {
		if (gSlots[i].param->Flags & MPF_STATE) {
			currentGlobalValues[i] = gSlots[i].param->DefValue;
		} else {
			currentGlobalValues[i] = gSlots[i].param->NoValue;
		}
	}

	// Initialize track parameter arrays for all tracks
	currentTrackValues.resize(numTracks);
	trackParamChanged.resize(numTracks);
	for (int t = 0; t < numTracks; t++) {
		currentTrackValues[t].resize(tSlots.size());
		trackParamChanged[t].resize(tSlots.size(), true);
		for (int i = 0; i < (int)tSlots.size(); i++) {
			if (tSlots[i].param->Flags & MPF_STATE) {
				currentTrackValues[t][i] = tSlots[i].param->DefValue;
			} else {
				currentTrackValues[t][i] = tSlots[i].param->NoValue;
			}
		}
	}

	resetTiming();
	machineReady = true;

	return true;
}

#endif

tresult PLUGIN_API BuzzProcessor::setState(IBStream* state)
{
	if (!state) return kResultFalse;

	IBStreamer streamer(state, kLittleEndian);

	// Step 1: Read all saved data from the stream into temporaries.
	// We must read everything before loading the machine, because
	// loadBuzzMachine() initializes the param arrays with defaults.

	// Read DLL path (length-prefixed string, max 1023 chars)
	char pathBuf[1024] = {0};
	Steinberg::int32 pathLen = 0;
	if (!streamer.readInt32(pathLen)) return kResultFalse;
	if (pathLen < 0 || pathLen >= 1024) return kResultFalse;
	if (pathLen > 0) {
		if (streamer.readRaw(pathBuf, pathLen) != pathLen) return kResultFalse;
		pathBuf[pathLen] = 0;
	}

	std::string savedDllPath = pathBuf;

	// Read bypass state (0 or 1, but accept any value)
	Steinberg::int32 bypass = 0;
	if (!streamer.readInt32(bypass)) return kResultFalse;

	// Read saved global parameter values
	std::vector<Steinberg::int32> savedGlobalValues;
	Steinberg::int32 numGlobal = 0;
	if (streamer.readInt32(numGlobal)) {
		// Clamp to sane range to prevent malicious allocation
		if (numGlobal < 0) numGlobal = 0;
		if (numGlobal > kMaxGlobalParams) numGlobal = kMaxGlobalParams;
		if (numGlobal > 0) {
			savedGlobalValues.resize(numGlobal);
			for (Steinberg::int32 i = 0; i < numGlobal; i++) {
				if (!streamer.readInt32(savedGlobalValues[i])) break;
			}
		}
	}

	// Read track params: numTracks, numParamsPerTrack, then values
	Steinberg::int32 savedNumTracks = 0;
	Steinberg::int32 savedNumTrackParams = 0;
	std::vector<std::vector<Steinberg::int32>> savedTrackValues;
	if (streamer.readInt32(savedNumTracks) && streamer.readInt32(savedNumTrackParams)) {
		// Validate both counts against hard limits
		if (savedNumTracks < 0) savedNumTracks = 0;
		if (savedNumTracks > kMaxTracks) return kResultFalse;
		if (savedNumTrackParams < 0) savedNumTrackParams = 0;
		if (savedNumTrackParams > kMaxTrackParams) return kResultFalse;

		if (savedNumTracks > 0 && savedNumTrackParams > 0) {
			savedTrackValues.resize(savedNumTracks);
			for (Steinberg::int32 t = 0; t < savedNumTracks; t++) {
				savedTrackValues[t].resize(savedNumTrackParams);
				for (Steinberg::int32 i = 0; i < savedNumTrackParams; i++) {
					if (!streamer.readInt32(savedTrackValues[t][i])) break;
				}
			}
		}
	}

	std::lock_guard<std::recursive_mutex> lock(machineMutex);
	bBypass = (bypass != 0);

	// Step 2: Load the machine (this sets param arrays to defaults)
	dllPath = savedDllPath;
	if (!dllPath.empty() && !machineReady) {
		if (loadBuzzMachine(dllPath)) {
			OutputDebugStringA("[BuzzBridge] Processor::setState: machine loaded, notifying controller\n");
			sendMachineLoadedToController();
		}
	}

	// Allocate all restored track slots before the next automation or tick.
	if (machineReady && savedNumTracks > 0 && savedNumTracks >= machineMinTracks &&
	    savedNumTracks <= machineMaxTracks && savedNumTracks != numTracks)
		setTrackCount(savedNumTracks);

	// Step 3: Overwrite defaults with saved values
	for (Steinberg::int32 i = 0; i < (Steinberg::int32)savedGlobalValues.size() &&
	     i < (Steinberg::int32)currentGlobalValues.size(); i++) {
		currentGlobalValues[i] = savedGlobalValues[i];
		globalParamChanged[i] = true;
	}

	for (Steinberg::int32 t = 0; t < (Steinberg::int32)savedTrackValues.size() &&
	     t < (Steinberg::int32)currentTrackValues.size(); t++) {
		for (Steinberg::int32 i = 0; i < (Steinberg::int32)savedTrackValues[t].size() &&
		     i < (Steinberg::int32)currentTrackValues[t].size(); i++) {
			currentTrackValues[t][i] = savedTrackValues[t][i];
			trackParamChanged[t][i] = true;
		}
	}

	resetTiming(); // Ensure saved values get sent on next tick
	stateJustRestored = true; // Protect saved values from stale defaults at offset zero.

	// Restore wave table
	Steinberg::int32 numWaves = 0;
	if (streamer.readInt32(numWaves) && numWaves > 0) {
		if (numWaves > kMaxWaveSlots) numWaves = kMaxWaveSlots;

		for (Steinberg::int32 i = 0; i < numWaves; i++) {
			Steinberg::int32 slotIdx = 0;
			if (!streamer.readInt32(slotIdx)) break;

			Steinberg::int32 pLen = 0;
			if (!streamer.readInt32(pLen)) break;

			if (pLen <= 0 || pLen > 4095) {
				// Skip invalid or oversized path entries
				// Use heap for skip buffer to avoid stack overflow
				if (pLen > 0 && pLen <= 65536) {
					std::vector<char> skip(pLen);
					streamer.readRaw(skip.data(), pLen);
				}
				continue;
			}
			if (slotIdx < WAVE_MIN || slotIdx > WAVE_MAX) {
				std::vector<char> skip(pLen);
				streamer.readRaw(skip.data(), pLen);
				continue;
			}

			char wavBuf[4096] = {};
			if (streamer.readRaw(wavBuf, pLen) == pLen) {
				wavBuf[pLen] = 0;
				std::string wavPath(wavBuf);
#ifdef BUZZVST_64BIT
				if (bridge.IsRunning()) {
					bridge.LoadWave(slotIdx, wavPath);
				}
				loadedWavePaths.push_back({slotIdx, wavPath});
#else
				auto* waveTable = loader.GetWaveTable();
				if (waveTable) waveTable->LoadWav(slotIdx, wavPath);
#endif
			}
		}

		// Notify controller of restored wave slot names
		sendWaveSlotsToController();
	}

	return kResultOk;
}

tresult PLUGIN_API BuzzProcessor::getState(IBStream* state)
{
	if (!state) return kResultFalse;

	// Take a consistent snapshot, then release the render lock before host I/O.
	std::unique_lock<std::recursive_mutex> lock(machineMutex);
	const auto path = dllPath;
	const bool bypass = bBypass;
	const auto globals = currentGlobalValues;
	const auto tracks = currentTrackValues;
	const int nTracks = numTracks;
	const int nTrackParams = numTrackParams;
#ifdef BUZZVST_64BIT
	const auto wavePaths = loadedWavePaths;
#else
	const auto wavePaths = loader.GetWaveTable()->GetLoadedPaths();
#endif
	lock.unlock();

	IBStreamer streamer(state, kLittleEndian);
	streamer.writeInt32((int32)path.size());
	if (!path.empty()) streamer.writeRaw((void*)path.data(), (int32)path.size());
	streamer.writeInt32(bypass ? 1 : 0);
	streamer.writeInt32((int32)globals.size());
	for (int value : globals) streamer.writeInt32(value);

	streamer.writeInt32(nTracks);
	streamer.writeInt32(nTrackParams);
	for (int t = 0; t < nTracks && t < (int)tracks.size(); ++t) {
		for (int i = 0; i < nTrackParams && i < (int)tracks[t].size(); ++i)
			streamer.writeInt32(tracks[t][i]);
	}

	streamer.writeInt32((int32)wavePaths.size());
	for (const auto& wp : wavePaths) {
		streamer.writeInt32(wp.slotIndex);
		streamer.writeInt32((int32)wp.filePath.size());
		if (!wp.filePath.empty()) streamer.writeRaw((void*)wp.filePath.data(), (int32)wp.filePath.size());
	}
	return kResultOk;
}

void BuzzProcessor::sendMachineLoadedToController()
{
	OutputDebugStringA("[BuzzBridge] Processor: sending BuzzMachineLoaded to controller\n");
	auto msg = owned(allocateMessage());
	if (!msg) return;

	msg->setMessageID("BuzzMachineLoaded");
	msg->getAttributes()->setBinary("Path",
		dllPath.c_str(), (Steinberg::uint32)dllPath.size());

	// Machine name
	std::string machineName;
#ifdef BUZZVST_64BIT
	machineName = bridgeMachineName;
#else
	auto* mInfo = loader.GetInfo();
	if (mInfo && mInfo->Name) machineName = mInfo->Name;
#endif
	if (!machineName.empty()) {
		msg->getAttributes()->setBinary("Name",
			machineName.c_str(), (Steinberg::uint32)machineName.size());
	}

	msg->getAttributes()->setInt("MinTracks", machineMinTracks);
	msg->getAttributes()->setInt("MaxTracks", machineMaxTracks);
	msg->getAttributes()->setInt("NumGlobal", (int)currentGlobalValues.size());
	msg->getAttributes()->setInt("NumTrackParams", numTrackParams);
	msg->getAttributes()->setInt("SampleRate", (int)processSetup.sampleRate);

	// Encode parameter info blob
	std::vector<char> paramBlob;
	auto appendInt = [&](int32_t v) {
		paramBlob.insert(paramBlob.end(), (char*)&v, (char*)&v + 4);
	};

#ifdef BUZZVST_64BIT
	int32_t totalParams = (int32_t)bridgeParamInfos.size();
	appendInt(totalParams);
	for (auto& pi : bridgeParamInfos) {
		appendInt(pi.type);
		appendInt(pi.minValue);
		appendInt(pi.maxValue);
		appendInt(pi.noValue);
		appendInt(pi.defValue);
		appendInt(pi.flags);
		int32_t nameLen = (int32_t)strnlen(pi.name, sizeof(pi.name));
		appendInt(nameLen);
		paramBlob.insert(paramBlob.end(), pi.name, pi.name + nameLen);
	}
#else
	auto* layout = loader.GetParamLayout();
	if (layout) {
		auto& gSlots = layout->GetGlobalSlots();
		auto& tSlots = layout->GetTrackSlots();
		int32_t totalParams = (int32_t)(gSlots.size() + tSlots.size());
		appendInt(totalParams);
		auto encodeParam = [&](const CMachineParameter* p) {
			appendInt(p->Type);
			appendInt(p->MinValue);
			appendInt(p->MaxValue);
			appendInt(p->NoValue);
			appendInt(p->DefValue);
			appendInt(p->Flags);
			const char* name = p->Name ? p->Name : "";
			int32_t nameLen = (int32_t)strlen(name);
			appendInt(nameLen);
			paramBlob.insert(paramBlob.end(), name, name + nameLen);
		};
		for (auto& s : gSlots) encodeParam(s.param);
		for (auto& s : tSlots) encodeParam(s.param);
	}
#endif

	if (!paramBlob.empty()) {
		msg->getAttributes()->setBinary("Params",
			paramBlob.data(), (Steinberg::uint32)paramBlob.size());
	}

	// Encode value descriptions for enum-like params (stepCount <= 64).
	// Format: numEntries (int32), then for each: paramIndex (int32),
	//   numValues (int32), then for each value: descLen (int32) + descString
	std::vector<char> descBlob;
	auto appendDescInt = [&](int32_t v) {
		descBlob.insert(descBlob.end(), (char*)&v, (char*)&v + 4);
	};
	int32_t numDescEntries = 0;
	size_t numEntriesOffset = descBlob.size();
	appendDescInt(0); // placeholder

#ifdef BUZZVST_64BIT
	// IMPORTANT: read from the pre-fetched cache (populated in
	// loadBuzzMachine while the bridge was idle). Do NOT call
	// bridge.DescribeValue here — this function runs on the message
	// thread while the audio thread is using the bridge pipe, and
	// concurrent pipe access corrupts the protocol.
	for (int p = 0; p < (int)bridgeParamInfos.size(); p++) {
		auto& pi = bridgeParamInfos[p];
		if (p >= (int)bridgeValueDescriptions.size()) break;
		const auto& descs = bridgeValueDescriptions[p];
		if (descs.empty()) continue;

		appendDescInt(p);
		appendDescInt((int32_t)descs.size());
		for (auto& d : descs) {
			int32_t dLen = (int32_t)d.size();
			appendDescInt(dLen);
			if (dLen > 0) descBlob.insert(descBlob.end(), d.begin(), d.end());
		}
		numDescEntries++;
	}
#else
	{
		auto* machine = loader.GetMachine();
		auto* layout = loader.GetParamLayout();
		if (machine && layout) {
			auto& gSlots = layout->GetGlobalSlots();
			auto& tSlots = layout->GetTrackSlots();
			int totalP = (int)(gSlots.size() + tSlots.size());
			for (int p = 0; p < totalP; p++) {
				const CMachineParameter* bp = (p < (int)gSlots.size())
					? gSlots[p].param : tSlots[p - gSlots.size()].param;
				int range = bp->MaxValue - bp->MinValue;
				if (range <= 0 || range > 64) continue;

				std::vector<std::string> descs(range + 1);
				bool hasAny = false;
				for (int v = bp->MinValue; v <= bp->MaxValue; v++) {
					const char* d = nullptr;
					SEH_Call([&]() { d = machine->DescribeValue(p, v); });
					if (d) {
						size_t dLen = 0;
						SEH_Call([&]() { dLen = strnlen(d, 255); });
						if (dLen > 0) { descs[v - bp->MinValue] = std::string(d, dLen); hasAny = true; }
					}
				}
				if (!hasAny) continue;

				appendDescInt(p);
				appendDescInt(range + 1);
				for (auto& d : descs) {
					int32_t dLen = (int32_t)d.size();
					appendDescInt(dLen);
					if (dLen > 0) descBlob.insert(descBlob.end(), d.begin(), d.end());
				}
				numDescEntries++;
			}
		}
	}
#endif

	// Patch the entry count
	memcpy(descBlob.data() + numEntriesOffset, &numDescEntries, 4);
	if (numDescEntries > 0) {
		msg->getAttributes()->setBinary("ValueDescs",
			descBlob.data(), (Steinberg::uint32)descBlob.size());
	}

	sendMessage(msg);
}

void BuzzProcessor::sendWaveSlotsToController()
{
#ifdef BUZZVST_64BIT
	// In 64-bit mode, the wave table lives in the bridge host.
	// Use loadedWavePaths to build slot names for the GUI.
	int maxSlot = 16;
	for (auto& entry : loadedWavePaths) {
		if (entry.slotIndex > maxSlot) maxSlot = entry.slotIndex;
	}

	std::vector<char> payload;
	int32_t numSlots = maxSlot;
	payload.insert(payload.end(), (char*)&numSlots, (char*)&numSlots + sizeof(numSlots));

	for (int i = 1; i <= maxSlot; i++) {
		std::string name;
		for (auto& entry : loadedWavePaths) {
			if (entry.slotIndex == i) {
				// Extract filename from path
				size_t lastSlash = entry.filePath.find_last_of("\\/");
				name = (lastSlash != std::string::npos)
					? entry.filePath.substr(lastSlash + 1) : entry.filePath;
				// Strip extension
				size_t dot = name.find_last_of('.');
				if (dot != std::string::npos) name = name.substr(0, dot);
				break;
			}
		}
		int32_t nameLen = (int32_t)name.size();
		payload.insert(payload.end(), (char*)&nameLen, (char*)&nameLen + sizeof(nameLen));
		if (nameLen > 0)
			payload.insert(payload.end(), name.begin(), name.end());
	}

	if (auto msg = owned(allocateMessage())) {
		msg->setMessageID("BuzzWaveSlots");
		msg->getAttributes()->setBinary("Slots", payload.data(), (Steinberg::uint32)payload.size());
		sendMessage(msg);
	}
#else
	auto* waveTable = loader.GetWaveTable();
	if (!waveTable) return;

	// Build payload: numSlots (int32) + [nameLen (int32) + nameData]...
	// Send names for slots 1..max where max = last loaded slot or 16
	int maxSlot = 16;
	for (int i = kMaxWaveSlots; i >= 1; i--) {
		if (waveTable->IsLoaded(i)) { maxSlot = i; break; }
	}
	if (maxSlot < 16) maxSlot = 16;

	std::vector<char> payload;
	int32_t numSlots = maxSlot;
	payload.insert(payload.end(), (char*)&numSlots, (char*)&numSlots + sizeof(numSlots));

	for (int i = 1; i <= maxSlot; i++) {
		const char* name = waveTable->GetWaveName(i);
		int32_t nameLen = (int32_t)strlen(name);
		payload.insert(payload.end(), (char*)&nameLen, (char*)&nameLen + sizeof(nameLen));
		if (nameLen > 0)
			payload.insert(payload.end(), name, name + nameLen);
	}

	if (auto msg = owned(allocateMessage())) {
		msg->setMessageID("BuzzWaveSlots");
		msg->getAttributes()->setBinary("Slots", payload.data(), (Steinberg::uint32)payload.size());
		sendMessage(msg);
	}
#endif
}

void BuzzProcessor::setTrackCount(int count)
{
	numTracks = count;

	// Resize track param arrays
	currentTrackValues.resize(numTracks);
	trackParamChanged.resize(numTracks);
	for (int t = 0; t < numTracks; t++) {
		if ((int)currentTrackValues[t].size() != numTrackParams) {
			currentTrackValues[t].resize(numTrackParams);
			trackParamChanged[t].resize(numTrackParams, true);
#ifdef BUZZVST_64BIT
			for (int i = 0; i < numTrackParams && (int)currentGlobalValues.size() + i < (int)bridgeParamInfos.size(); i++) {
				auto& pi = bridgeParamInfos[(int)currentGlobalValues.size() + i];
				if (pi.flags & MPF_STATE) {
					currentTrackValues[t][i] = pi.defValue;
				} else {
					currentTrackValues[t][i] = pi.noValue;
				}
			}
#else
			auto* layout = loader.GetParamLayout();
			auto& tSlots = layout->GetTrackSlots();
			for (int i = 0; i < (int)tSlots.size(); i++) {
				if (tSlots[i].param->Flags & MPF_STATE) {
					currentTrackValues[t][i] = tSlots[i].param->DefValue;
				} else {
					currentTrackValues[t][i] = tSlots[i].param->NoValue;
				}
			}
#endif
		}
	}

	// Tell the machine about the new track count
#ifdef BUZZVST_64BIT
	bridge.SetNumTracks(numTracks);
#else
	if (auto* machine = loader.GetMachine()) {
		SEH_Call([&]() { machine->SetNumTracks(numTracks); });
	}
#endif
}

tresult PLUGIN_API BuzzProcessor::notify(IMessage* message)
{
	if (!message) return kInvalidArgument;

	std::lock_guard<std::recursive_mutex> lock(machineMutex);

	// Handle track count change
	if (strcmp(message->getMessageID(), "BuzzSetNumTracks") == 0) {
		Steinberg::int64 newCount = 0;
		if (message->getAttributes()->getInt("Count", newCount) == kResultOk) {
			int n = (int)newCount;
			if (n >= machineMinTracks && n <= machineMaxTracks && n <= kMaxTracks && n != numTracks) {
				setTrackCount(n);
			}
		}
		return kResultOk;
	}

	// Handle DLL path change message from controller
	if (strcmp(message->getMessageID(), "BuzzDllPath") == 0) {
		OutputDebugStringA("[BuzzBridge] BuzzDllPath handler entered\n");
		const void* data = nullptr;
		Steinberg::uint32 size = 0;
		tresult br = message->getAttributes()->getBinary("Path", data, size);
		{
			char dbg[512];
			snprintf(dbg, sizeof(dbg), "[BuzzBridge] BuzzDllPath: getBinary=%d size=%u machineReady=%d dllPath='%s'\n",
				(int)br, (unsigned)size, (int)machineReady, dllPath.c_str());
			OutputDebugStringA(dbg);
		}
		if (br == kResultOk && size > 0) {
			std::string newPath((const char*)data, size);
			{
				char dbg[512];
				snprintf(dbg, sizeof(dbg), "[BuzzBridge] BuzzDllPath: newPath='%s' willLoad=%d\n",
					newPath.c_str(), (int)(newPath != dllPath || !machineReady));
				OutputDebugStringA(dbg);
			}
			if (newPath != dllPath || !machineReady) {
				// notify() holds machineMutex, so loading here is safe even while
				// process() is running. It also works when the host suspends audio.
				dllPath = newPath;
#ifndef BUZZVST_64BIT
				if (machineReady) {
					loader.Unload();
					machineReady = false;
				}
#endif
				OutputDebugStringA("[BuzzBridge] Processor: loading machine...\n");
				std::string error;
				if (loadBuzzMachine(dllPath, &error)) {
					OutputDebugStringA("[BuzzBridge] Processor: machine loaded OK\n");
					sendMachineLoadedToController();
				} else {
					OutputDebugStringA("[BuzzBridge] Processor: loadBuzzMachine FAILED\n");
					if (auto msg = owned(allocateMessage())) {
						msg->setMessageID("BuzzMachineLoadFailed");
						msg->getAttributes()->setBinary("Path",
							dllPath.c_str(), (Steinberg::uint32)dllPath.size());
						if (!error.empty())
							msg->getAttributes()->setBinary("Reason", error.data(), (Steinberg::uint32)error.size());
						sendMessage(msg);
					}
				}
			} else {
				// A repeated selection still needs a completion response.
				sendMachineLoadedToController();
			}
		}
		return kResultOk;
	}

	// Handle wave loading from controller
	if (strcmp(message->getMessageID(), "BuzzLoadWaves") == 0) {
		const void* data = nullptr;
		Steinberg::uint32 size = 0;
		if (message->getAttributes()->getBinary("Waves", data, size) == kResultOk && size >= 4) {
			const char* ptr = (const char*)data;
			int32_t numPaths = *(const int32_t*)ptr;
			ptr += sizeof(int32_t);

			for (int32_t i = 0; i < numPaths; i++) {
				if ((ptr - (const char*)data) + 4 > (int)size) break;
				int32_t pathLen = *(const int32_t*)ptr;
				ptr += sizeof(int32_t);
				if (pathLen <= 0 || (ptr - (const char*)data) + pathLen > (int)size) break;

				std::string wavPath(ptr, pathLen);
				ptr += pathLen;

#ifdef BUZZVST_64BIT
				{
					// Find first free slot (1-based, like BuzzWaveTable::GetFreeWave)
					int freeSlot = 1;
					for (auto& entry : loadedWavePaths) {
						if (entry.slotIndex >= freeSlot) freeSlot = entry.slotIndex + 1;
					}
					if (bridge.LoadWave(freeSlot, wavPath)) {
						loadedWavePaths.push_back({freeSlot, wavPath});
					}
				}
#else
				auto* waveTable = loader.GetWaveTable();
				if (waveTable) waveTable->LoadWavAuto(wavPath);
#endif
			}
			sendWaveSlotsToController();
		}
		return kResultOk;
	}

	// Handle single slot load/replace
	if (strcmp(message->getMessageID(), "BuzzLoadWaveSlot") == 0) {
		const void* data = nullptr;
		Steinberg::uint32 size = 0;
		if (message->getAttributes()->getBinary("Wave", data, size) == kResultOk && size >= 12) {
			const char* ptr = (const char*)data;
			int32_t num = *(const int32_t*)ptr; ptr += 4;
			int32_t slotIdx = *(const int32_t*)ptr; ptr += 4;
			int32_t pathLen = *(const int32_t*)ptr; ptr += 4;

			if (pathLen > 0 && (int)(ptr - (const char*)data) + pathLen <= (int)size) {
				std::string wavPath(ptr, pathLen);
#ifdef BUZZVST_64BIT
				// Send wave to the bridge host (which has the actual wave table)
				OutputDebugStringA("[BuzzBridge] Loading wave via bridge\n");
				if (bridge.LoadWave(slotIdx, wavPath)) {
					// Track for state persistence
					// Remove existing entry for this slot
					loadedWavePaths.erase(
						std::remove_if(loadedWavePaths.begin(), loadedWavePaths.end(),
							[slotIdx](const WavePathEntry& e) { return e.slotIndex == slotIdx; }),
						loadedWavePaths.end());
					loadedWavePaths.push_back({slotIdx, wavPath});
				}
#else
				auto* waveTable = loader.GetWaveTable();
				if (waveTable) {
					waveTable->LoadWav(slotIdx, wavPath);
				}
#endif
				sendWaveSlotsToController();
			}
		}
		return kResultOk;
	}

	return AudioEffect::notify(message);
}

} // namespace BuzzVst
