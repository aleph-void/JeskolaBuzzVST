#pragma once

#include "public.sdk/source/vst/vstaudioeffect.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "../buzz/BuzzMachineLoader.h"
#include "../buzz/BuzzParamLayout.h"
#include "../common/SEHGuard.h"
#include "../resample/BuzzResampler.h"
#include "plugids.h"

#ifdef BUZZVST_64BIT
#include "../bridge/BridgeClient.h"
#endif

#include <vector>
#include <string>
#include <bitset>
#include <mutex>
#include <atomic>

namespace BuzzVst {

using namespace Steinberg;
using namespace Steinberg::Vst;

// Base processor class shared between Generator and Effect variants.
// In 32-bit mode: loads Buzz machines directly via BuzzMachineLoader.
// In 64-bit mode: delegates to a 32-bit bridge host process via BridgeClient.
class BuzzProcessor : public AudioEffect {
public:
	BuzzProcessor();
	~BuzzProcessor() override;

	// AudioEffect overrides
	tresult PLUGIN_API initialize(FUnknown* context) SMTG_OVERRIDE;
	tresult PLUGIN_API terminate() SMTG_OVERRIDE;
	tresult PLUGIN_API setActive(TBool state) SMTG_OVERRIDE;
	tresult PLUGIN_API process(ProcessData& data) SMTG_OVERRIDE;
	tresult PLUGIN_API setState(IBStream* state) SMTG_OVERRIDE;
	tresult PLUGIN_API getState(IBStream* state) SMTG_OVERRIDE;
	tresult PLUGIN_API setupProcessing(ProcessSetup& newSetup) SMTG_OVERRIDE;
	tresult PLUGIN_API canProcessSampleSize(int32 symbolicSampleSize) SMTG_OVERRIDE;
	tresult PLUGIN_API notify(IMessage* message) SMTG_OVERRIDE;

protected:
	// Override in subclass to set up audio buses
	virtual void setupBuses() = 0;

	// Override in subclass to process audio through the Buzz machine
	virtual void processAudioBlock(float** inputs, float** outputs,
	                                int32 numInputChannels, int32 numOutputChannels,
	                                int32 numSamples) = 0;

	// Check if this processor accepts the given machine type
	virtual bool acceptsMachineType(int type) const = 0;

	// Host queues remain valid only during process().
	struct ParamCursor {
		IParamValueQueue* queue;
		ParamID id;
		int32 index;
		int32 offset;
		ParamValue value;
	};
	std::vector<ParamCursor> automation;
	ParamCursor processParameterChanges(IParameterChanges* changes);
	int32 applyParameterChanges(int32 offset);
	void setParameter(ParamID id, ParamValue value);

	// Collect this block's MIDI events into blockEvents, sorted by sample
	// offset. They are applied inside the chunk loop at their offsets.
	void collectMidiEvents(IEventList* events);
	void rememberReleases(IEventList* events);
	void replayReleases();
	void setTrackCount(int count);

	// Apply one MIDI event (note, CC, pressure) to the machine/param buffers.
	// Returns true if a tick should fire immediately at the event's position
	// (note events — so they don't wait out the tempo-derived tick countdown).
	bool applyMidiEvent(const Event& event);

	// Write a Buzz note value into the first pt_note parameter found.
	// If velocity >= 0, also write it to the volume/velocity param following the note.
	void writeNoteToParams(int buzzNote, int velocity = -1);

	// Update master info from process context
	void updateMasterInfo(ProcessContext* ctx);
	void resetTiming();
	void dispatchTick(int samplesPerTick);

	// Load or reload the Buzz machine DLL
	bool loadBuzzMachine(const std::string& path, std::string* error = nullptr);

	// Send wave slot names to the controller for GUI display
	void sendWaveSlotsToController();

	// Notify controller that a machine was successfully loaded
	void sendMachineLoadedToController();

	// 32-bit direct loader (always present for compilation, but only
	// actively used in 32-bit builds)
	BuzzMachineLoader loader;

	// Serialize machine replacement and track/wave edits with rendering.
	// Also protects command framing on the shared bridge pipe. The audio
	// thread only tries the lock and never waits for a control operation.
	std::recursive_mutex machineMutex;

#ifdef BUZZVST_64BIT
	BridgeClient bridge;
	PTP_WORK recoveryWork = nullptr;
	std::atomic<bool> recovering{false};
	std::string activeBridgeDll;
	int healthyFramesNeeded = 0;
	void recoverBridge();
	bool restoreBridge();
	void stopRecovery();
	std::vector<BridgeTickParam> tickParams;
	std::string bridgeHostPath;
	std::vector<BridgeParamInfo> bridgeParamInfos; // cached for sending to controller
	std::string bridgeMachineName; // cached machine name from bridge
	// Value descriptions cached at load time so sendMachineLoadedToController
	// doesn't have to hammer the bridge pipe from the message thread while
	// the audio thread is using it. Outer vector is indexed by flat param
	// index (globals first, then track params), inner vector is indexed by
	// value - minValue. Empty inner vector means "no descriptions for this
	// param" (either out of range or all blank).
	std::vector<std::vector<std::string>> bridgeValueDescriptions;
	// Cached note/velocity slot indices for writeNoteToParams (since loader is unavailable)
	int bridgeGlobalNoteSlot = -1;
	int bridgeGlobalVelSlot = -1;
	int bridgeGlobalTrigSlot = -1; // non-state byte trigger in globals (e.g. ld clap Velocity)
	int bridgeTrackNoteSlot = -1;
	int bridgeTrackVelSlot = -1;
	int bridgeTrackTrigSlot = -1; // pt_switch trigger (for machines without pt_note)
	int bridgeNumGlobalParams = 0;
	bool ensureBridgeRunning();
#endif

	std::string dllPath;
	bool machineReady = false;

	// Wave paths loaded via bridge (for state persistence in 64-bit mode)
	struct WavePathEntry { int slotIndex; std::string filePath; };
	std::vector<WavePathEntry> loadedWavePaths;

	// Machine info (populated from loader in 32-bit, or bridge in 64-bit)
	int machineType = 0;
	int machineFlags = 0;

	// Current parameter values (Buzz integer values)
	std::vector<int> currentGlobalValues;
	// Track parameters: outer = track index, inner = param index within track
	std::vector<std::vector<int>> currentTrackValues;

	// Flags for which params changed since last tick
	std::vector<bool> globalParamChanged;
	std::vector<std::vector<bool>> trackParamChanged;

	// Track management
	int numTracks = 1;
	int machineMinTracks = 0;
	int machineMaxTracks = 0;
	int numTrackParams = 0; // params per track

	// Deferred note-off: if a note-off arrives before a pending note-on is ticked,
	// defer it so the machine sees the note-on first.
	bool pendingNoteOff = false;
	bool noteOnPending = false;
	bool eventTick = false;
	// Audio-thread only, including blocks for which machineMutex was busy.
	std::bitset<16 * 128> missedReleases;

	// Events for the current block, sorted by sample offset (member to avoid
	// reallocating on the audio thread every block)
	struct ScheduledEvent { Event event; int32 order; };
	std::vector<ScheduledEvent> blockEvents;

	// Cached master info to avoid sending SetMasterInfo on every process() call
	double tempo = 125.0;

	// Tick timing
	// Leave the fractional part in the countdown across tempo ticks.
	double samplesUntilNextTick = 0;
	double tickPeriod = 60.0 * kBuzzMachineRate / (125.0 * 4);
	bool firstTick = true;

	// Ignore stale controller defaults at offset zero after a restore.
	// Later points in the first block are still scheduled automation.
	bool stateJustRestored = false;

	// Bypass
	bool bBypass = false;

	// Work buffers for Buzz's 256-sample limit. Oversized to 2x + slop
	// because some machines (e.g. Rout 909 via DSP_Add/DSP_Zero from
	// dsplib.dll; Ruff SPECCY II and other MDK-derived generators)
	// interpret psamples as stereo-interleaved and write up to
	// 2 * numsamples floats into it, or simply write past the nominal
	// numsamples end. Without the extra room a single Work call can
	// overflow this class member into adjacent members / vtable and
	// either crash (debug heap / /GS) or silently corrupt. This was
	// the cause of the "loading Rout 909 crashes BespokeSynth" reports.
	float workBufLeft[MAX_BUFFER_LENGTH * 2 + 16];
	float workBufRight[MAX_BUFFER_LENGTH * 2 + 16];

	// ---- Sample-rate conversion (Buzz machines assume 44100 Hz) ----
	bool needsResampling = false;  // true when host rate != 44100

	// Whether to actually resample.  Both generators and effects run at 44100
	// internally — most Buzz machines have hardcoded DSP for that rate.
	bool shouldResample() const { return needsResampling; }

	// Resamplers (per-channel): output upsamplers + input downsamplers (effects)
	BuzzResampler resamplerOutL, resamplerOutR;
	BuzzResampler resamplerInL, resamplerInR;
	bool sharedOutputHistory = true;

	// Intermediate buffers for machine-rate audio (allocated when resampling)
	std::vector<float> resampleBufOutL, resampleBufOutR;
	std::vector<float> resampleBufInL, resampleBufInR;

	// Compute how many machine-rate samples to generate for a given host block
	int computeMachineSamples(int hostSamples) const;

	// Initialise or tear down resamplers based on current host sample rate
	void updateResamplers();
	void writeResampledOutput(ProcessData& data, int machineSamples,
	                          bool startBypass, const ParamCursor& bypassStart);
};

} // namespace BuzzVst
