#include "TestFramework.h"
#include "vst3/GeneratorProcessor.h"
#include "vst3/EffectProcessor.h"
#include "public.sdk/source/common/memorystream.h"
#include "public.sdk/source/vst/hosting/eventlist.h"
#include "public.sdk/source/vst/hosting/parameterchanges.h"
#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>

using namespace BuzzVst;
using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {
class TimingProcessor : public GeneratorProcessor {
public:
	using BuzzProcessor::machineMutex;
	using BuzzProcessor::setTrackCount;
	bool prepare(double rate, int maxBlock) {
		ProcessSetup setup{};
		setup.sampleRate = rate;
		setup.maxSamplesPerBlock = maxBlock;
		setup.symbolicSampleSize = kSample32;
		if (setupProcessing(setup) != kResultOk) return false;
#ifdef BUZZVST_64BIT
		bridgeHostPath = BUZZ_TEST_BRIDGE_DIR "/BuzzBridgeHost32.exe";
#endif
		return loadBuzzMachine(BUZZ_TEST_BRIDGE_DIR "/BuzzTimingMachine.dll");
	}
};

struct Block {
	std::vector<float> left, right;
	float* channels[2];
	AudioBusBuffers output{};
	ProcessContext context{};
	EventList events;
	ProcessData data{};

	Block(int count, double tempo) : left(count), right(count), channels{left.data(), right.data()} {
		output.numChannels = 2;
		// Deterministic timing tests can render one frame per callback on
		// heavily loaded CI runners. Fault tests and benchmarks opt into realtime.
		data.processMode = kOffline;
		output.channelBuffers32 = channels;
		context.state = ProcessContext::kTempoValid;
		context.tempo = tempo;
		data.processContext = &context;
		data.numSamples = count;
		data.numOutputs = 1;
		data.outputs = &output;
		data.inputEvents = &events;
	}
	void note(int offset, bool on, int pitch = 60, int channel = 0) {
		Event event{};
		event.sampleOffset = offset;
		event.type = on ? Event::kNoteOnEvent : Event::kNoteOffEvent;
		if (on) {
			event.noteOn.pitch = pitch;
			event.noteOn.channel = channel;
			event.noteOn.velocity = 1.f;
		} else {
			event.noteOff.pitch = 60;
		}
		events.addEvent(event);
	}
};
}

TEST(MachineTiming, FractionalTicksStayOnGrid) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 1024));
	Block block(1024, 120.75);
	const double period = 44100. * 60. / (4 * block.context.tempo);
	int tick = 0;
	for (int b = 0; b < 512; ++b) {
		processor.process(block.data);
		for (int i = 0; i < block.data.numSamples; ++i) {
			if (block.left[i] == 0) continue;
			int pos = b * block.data.numSamples + i;
			ASSERT_NEAR(pos, tick * period, 1.0);
			ASSERT_NEAR(block.left[i] * kVst3ToBuzzScale, period, 1.0);
			++tick;
		}
	}
	ASSERT_EQ(tick, (int)std::ceil(512 * 1024 / period));
}

TEST(MachineTiming, TempoChangePreservesPhaseAcrossMissingContext) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.getProcessContextRequirements() & IProcessContextRequirements::kNeedTempo);
	ASSERT_TRUE(processor.prepare(44100, 5000));
	Block block(5000, 120.125);
	block.data.numSamples = 1000;
	processor.process(block.data);
	block.context.tempo = 120.875;
	processor.process(block.data);
	block.context.tempo = std::numeric_limits<double>::quiet_NaN();
	processor.process(block.data);
	block.data.processContext = nullptr;
	block.data.numSamples = 5000;
	processor.process(block.data);
	const double period = 44100. * 60. / (4 * 120.875);
	const int expected = (int)(period - 1000. * 120.125 / 120.875) - 2000;
	for (int i = 0; i < block.data.numSamples; ++i) {
		if (i == expected) ASSERT_NEAR(block.left[i] * kVst3ToBuzzScale, period, 1.0);
		else ASSERT_EQ(block.left[i], 0.f);
	}
}

TEST(MachineTiming, AutomationWaitsForItsOffset) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 11027));
	Block block(11027, 120);
	ParameterChanges changes;
	int32 index = 0;
	auto* queue = changes.addParameterData(kBuzzTrackParamBase, index);
	ASSERT_TRUE(queue);
	queue->addPoint(5513, 1., index);
	block.data.inputParameterChanges = &changes;
	processor.process(block.data);
	ASSERT_EQ(block.left[1], 0.f);
	ASSERT_EQ(block.left[5513], 0.f);
	ASSERT_EQ(block.left[11026], -0.125f);
}

TEST(MachineTiming, BypassUsesEveryPointAndAcceptsZeroFrameFlush) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 64));
	Block block(64, 120);
	block.note(0, true);
	ParameterChanges changes;
	int32 index = 0;
	auto* queue = changes.addParameterData(kBypassParamID, index);
	ASSERT_TRUE(queue);
	queue->addPoint(16, 1., index);
	queue->addPoint(47, 0., index);
	block.data.inputParameterChanges = &changes;
	processor.process(block.data);
	for (int i = 1; i < 64; ++i)
		ASSERT_EQ(block.left[i], i >= 16 && i < 47 ? 0.f : -0.375f);

	changes.clearQueue();
	queue = changes.addParameterData(kBypassParamID, index);
	queue->addPoint(0, 1., index);
	ProcessData flush{};
	flush.inputParameterChanges = &changes;
	processor.process(flush);
	block.data.inputParameterChanges = nullptr;
	block.events.clear();
	processor.process(block.data);
	for (float sample : block.left) ASSERT_EQ(sample, 0.f);
}

TEST(MachineTiming, NotesDoNotRestartTempoClock) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 11026));
	Block block(11026, 120);
	block.note(700, false); // deliberately out of order
	block.note(300, true);
	processor.process(block.data);
	ASSERT_GT(block.left[300], 0.f);
	ASSERT_EQ(block.left[301], -0.375f);
	ASSERT_GT(block.left[700], 0.f);
	ASSERT_EQ(block.left[701], 0.f);
	ASSERT_GT(block.left[11025], 0.f);
}

TEST(MachineTiming, CoincidentReleaseReachesBothGates) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 128));
	Block block(128, 125);
	block.note(17, true);
	block.note(17, false);
	processor.process(block.data);
	ASSERT_GT(block.left[17], 0.f);
	ASSERT_GT(block.left[18], 0.f);
	ASSERT_EQ(block.left[19], 0.f);
}

TEST(MachineTiming, BusyControlThreadCannotSwallowRelease) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 64));
	Block block(64, 120);
	block.note(0, true);
	processor.process(block.data);
	ASSERT_EQ(block.left[1], -0.375f);
	block.events.clear();
	block.note(17, false);
	{
		std::lock_guard<std::recursive_mutex> editing(processor.machineMutex);
		std::thread render([&] { processor.process(block.data); });
		render.join();
	}
	ASSERT_EQ(block.output.silenceFlags, 3);
	for (float sample : block.left) ASSERT_EQ(sample, 0.f);
	block.events.clear();
	processor.process(block.data);
	ASSERT_GT(block.left[0], 0.f);
	ASSERT_EQ(block.left[1], 0.f);
}

TEST(MachineTiming, RestoredTrackIsAppliedOnFirstTick) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 64));
	processor.setTrackCount(2);
	ParameterChanges changes;
	int32 index = 0;
	auto* queue = changes.addParameterData(kBuzzTrackParamBase + kTrackParamStride, index);
	queue->addPoint(0, 1., index);
	ProcessData flush{};
	flush.inputParameterChanges = &changes;
	processor.process(flush);
	MemoryStream saved;
	ASSERT_EQ(processor.getState(&saved), kResultOk);
	processor.setTrackCount(1);
	ASSERT_EQ(saved.seek(0, IBStream::kIBSeekSet, nullptr), kResultOk);
	ASSERT_EQ(processor.setState(&saved), kResultOk);
	Block block(64, 120);
	processor.process(block.data);
	ASSERT_GT(block.left[0], 0.f);
	ASSERT_EQ(block.left[1], -0.125f);
}

TEST(MachineTiming, RestoreKeepsLaterAutomationInFirstBlock) {
	for (double rate : {44100., 48000.}) {
		TimingProcessor processor;
		ASSERT_TRUE(processor.prepare(rate, 128));
		MemoryStream saved;
		ASSERT_EQ(processor.getState(&saved), kResultOk);
		ASSERT_EQ(saved.seek(0, IBStream::kIBSeekSet, nullptr), kResultOk);
		ASSERT_EQ(processor.setState(&saved), kResultOk);
		Block block(128, 120);
		block.note(0, true);
		ParameterChanges changes;
		int32 index = 0;
		auto* queue = changes.addParameterData(kBypassParamID, index);
		queue->addPoint(0, 1., index); // Stale controller default at project load.
		queue->addPoint(49, 1., index);
		queue->addPoint(91, 0., index);
		block.data.inputParameterChanges = &changes;
		processor.process(block.data);
		ASSERT_NEAR(block.left[40], -0.375f, 0.001);
		for (int i = 49; i < 91; ++i) ASSERT_EQ(block.left[i], 0.f);
		ASSERT_NEAR(block.left[127], -0.375f, 0.001);
	}
}

TEST(MachineTiming, ReactivationDoesNotRetriggerLastNote) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 64));
	Block block(64, 125);
	block.note(0, true);
	processor.process(block.data);
	ASSERT_EQ(block.left[1], -0.375f);
	processor.setActive(false);
	processor.setActive(true);
	block.events.clear();
	processor.process(block.data);
	ASSERT_GT(block.left[0], 0.f);
	ASSERT_EQ(block.left[1], 0.f);
}

TEST(MachineTiming, ResampledNotesIndependentOfBlockSize) {
	for (double rate : {22050., 48000., 96000., 192000.}) {
		TimingProcessor processor;
		constexpr int total = 2048;
		ASSERT_TRUE(processor.prepare(rate, total));
		Block block(total, 125);
		const int positions[] = {0, 31, 32, 67, 112, 127, 128, 380, 773, 1024, 1823, 1999};
		std::vector<float> reference;
		for (int size : {total, 31, 1}) {
			if (size != total) {
				processor.setActive(false);
				processor.setActive(true);
			}
			std::vector<float> audio;
			for (int offset = 0; offset < total; offset += size) {
				int count = std::min(size, total - offset);
				block.data.numSamples = count;
				block.events.clear();
				bool on = true;
				for (int pos : positions) {
					if (pos >= offset && pos < offset + count) block.note(pos - offset, on);
					on = !on;
				}
				processor.process(block.data);
				audio.insert(audio.end(), block.left.begin(), block.left.begin() + count);
			}
			if (size == total) {
				ASSERT_GT(*std::max_element(audio.begin(), audio.end()), 0.05f);
				reference = audio;
			} else {
				for (int i = 0; i < total; ++i) ASSERT_NEAR(audio[i], reference[i], 1.e-6);
			}
		}
	}
}

#ifdef BUZZVST_64BIT
TEST(MachineTiming, HungWorkOrDeadChildReturnsSilenceAndRecovers) {
	using Clock = std::chrono::steady_clock;
	for (int pitch : {125, 124}) {
		TimingProcessor processor;
		ASSERT_TRUE(processor.prepare(44100, 256));
		processor.setTrackCount(2);
		Block block(256, 120);
		block.data.processMode = kRealtime;
		block.note(0, true, pitch, 15);
		auto start = Clock::now();
		processor.process(block.data);
		std::printf(" pitch %d returned in %.2f ms ", pitch,
			std::chrono::duration<double, std::milli>(Clock::now() - start).count());
		ASSERT_TRUE(Clock::now() - start < std::chrono::milliseconds(250));
		for (float sample : block.left) ASSERT_EQ(sample, 0.f);
		block.events.clear();
		// Keep rendering while the helper restarts. Its old gate must stay off.
		bool recovered = false;
		while (Clock::now() - start < std::chrono::seconds(5)) {
			auto before = Clock::now();
			processor.process(block.data);
			ASSERT_TRUE(Clock::now() - before < std::chrono::milliseconds(250));
			ASSERT_EQ(block.left[1], 0.f);
			if (block.left[0] > 0.f) { recovered = true; break; }
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		}
		ASSERT_TRUE(recovered);
		// The replacement must also have the second track allocated.
		ParameterChanges changes;
		int32 index = 0;
		auto* q = changes.addParameterData(kBuzzTrackParamBase + kTrackParamStride, index);
		q->addPoint(0, 1., index);
		block.data.inputParameterChanges = &changes;
		block.note(0, false);
		processor.process(block.data);
		ASSERT_EQ(block.left[1], -0.125f);
		block.data.inputParameterChanges = nullptr;
		block.events.clear();
		block.note(0, true);
		processor.process(block.data);
		ASSERT_EQ(block.left[1], -0.375f);
	}
}

TEST(MachineTiming, TimedOutEffectKeepsInPlaceDryInput) {
	// Use the generator fixture as a deliberately destructive effect.
	class Effect : public EffectProcessor {
	public:
		bool acceptsMachineType(int) const override { return true; }
		bool prepare(double rate) {
			ProcessSetup setup{};
			setup.sampleRate = rate;
			setup.maxSamplesPerBlock = 512;
			if (setupProcessing(setup) != kResultOk) return false;
			bridgeHostPath = BUZZ_TEST_BRIDGE_DIR "/BuzzBridgeHost32.exe";
			if (!loadBuzzMachine(BUZZ_TEST_BRIDGE_DIR "/BuzzTimingMachine.dll")) return false;
			machineType = MT_EFFECT;
			return true;
		}
	};
	for (double rate : {44100., 48000.}) {
		Effect effect;
		ASSERT_TRUE(effect.prepare(rate));
		Block block(512, 120);
		block.data.processMode = kRealtime;
		block.data.inputs = &block.output;
		block.data.numInputs = 1;
		block.note(300, true, 125, 15);
		for (int i = 0; i < 512; ++i) {
			block.left[i] = i / 512.f;
			block.right[i] = -block.left[i];
		}
		effect.process(block.data);
		for (int i = 0; i < 512; ++i) {
			ASSERT_EQ(block.left[i], i / 512.f);
			ASSERT_EQ(block.right[i], -i / 512.f);
		}
	}
}

TEST(MachineTiming, LateReplyIsDrainedBeforeNextWork) {
	BridgeClient bridge;
	ASSERT_TRUE(bridge.Start(BUZZ_TEST_BRIDGE_DIR "/BuzzBridgeHost32.exe"));
	ASSERT_TRUE(bridge.LoadDll(BUZZ_TEST_BRIDGE_DIR "/BuzzTimingMachine.dll"));
	ASSERT_TRUE(bridge.InitMachine());
	bridge.BeginAudioBlock(BridgeClient::Clock::now() + std::chrono::milliseconds(10));
	ASSERT_TRUE(bridge.SendMidiNote(15, 126, 127));
	ASSERT_FALSE(bridge.Work(64, WM_WRITE));
	ASSERT_FALSE(bridge.EndAudioBlock());
	ASSERT_FALSE(bridge.IsRunning());
	ASSERT_FALSE(bridge.GetAudio());
	ASSERT_FALSE(bridge.Ping());
	std::this_thread::sleep_for(std::chrono::milliseconds(120));
	ASSERT_TRUE(bridge.DrainLateBlock());
	ASSERT_TRUE(bridge.Ping());
	ASSERT_TRUE(bridge.Work(64, WM_WRITE));
	ASSERT_EQ(bridge.GetAudio()->outputLeft[1], 0.f);
}

TEST(MachineTiming, TrailingMidiAndOversizedTickRespectDeadline) {
	for (int mode : {0, 1, 2}) {
		BridgeClient bridge;
		ASSERT_TRUE(bridge.Start(BUZZ_TEST_BRIDGE_DIR "/BuzzBridgeHost32.exe"));
		ASSERT_TRUE(bridge.LoadDll(BUZZ_TEST_BRIDGE_DIR "/BuzzTimingMachine.dll"));
		ASSERT_TRUE(bridge.InitMachine());
		std::vector<BridgeTickParam> large(600, {1000, NOTE_OFF});
		auto start = BridgeClient::Clock::now();
		bridge.BeginAudioBlock(start + std::chrono::milliseconds(10));
		ASSERT_TRUE(bridge.SendMidiNote(15, mode == 1 ? 122 : 123, 127));
		if (mode == 1) ASSERT_FALSE(bridge.Tick(large));
		if (mode == 2) {
			for (int i = 0; i < 100 && bridge.IsRunning(); ++i)
				bridge.SendMidiNote(0, 60, 0);
		}
		ASSERT_FALSE(bridge.EndAudioBlock());
		ASSERT_TRUE(BridgeClient::Clock::now() - start < std::chrono::milliseconds(250));
		bridge.Stop();
		ASSERT_TRUE(BridgeClient::Clock::now() - start < std::chrono::milliseconds(950));
	}
}

TEST(MachineTiming, OfflineRenderWaitsForSlowWork) {
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(44100, 128));
	Block block(128, 120);
	block.data.processMode = kOffline;
	block.note(0, true, 126, 15);
	processor.process(block.data);
	ASSERT_EQ(block.left[1], -0.375f);
}

TEST(MachineTiming, ShutdownInterruptsBlockedControlRead) {
	BridgeClient bridge;
	ASSERT_TRUE(bridge.Start(BUZZ_TEST_BRIDGE_DIR "/BuzzBridgeHost32.exe"));
	ASSERT_TRUE(bridge.LoadDll(BUZZ_TEST_BRIDGE_DIR "/BuzzTimingMachine.dll"));
	ASSERT_TRUE(bridge.InitMachine());
	const auto start = BridgeClient::Clock::now();
	bool delivered = false;
	std::thread control([&] { delivered = bridge.SendMidiNote(15, 123, 127); });
	std::this_thread::sleep_for(std::chrono::milliseconds(30));
	bridge.InterruptControlWaits();
	control.join();
	bridge.Stop();
	ASSERT_FALSE(delivered);
	ASSERT_TRUE(BridgeClient::Clock::now() - start < std::chrono::milliseconds(950));
}

TEST(MachineTiming, FailedWorkCannotReplayPreviousAudio) {
	BridgeClient bridge;
	ASSERT_TRUE(bridge.Start(BUZZ_TEST_BRIDGE_DIR "/BuzzBridgeHost32.exe"));
	auto* audio = bridge.GetAudio();
	ASSERT_TRUE(audio);
	audio->hasOutput = 1;
	ASSERT_FALSE(bridge.Work(64, WM_WRITE)); // No machine loaded.
	ASSERT_EQ(audio->hasOutput, 0);
	ASSERT_TRUE(bridge.Ping());
}

TEST(MachineTiming, BatchedCommandsDrainAllReplies) {
	BridgeClient bridge;
	ASSERT_TRUE(bridge.Start(BUZZ_TEST_BRIDGE_DIR "/BuzzBridgeHost32.exe"));
	bridge.BeginAudioBlock();
	ASSERT_TRUE(bridge.Tick({{-1, 5292}}));
	ASSERT_FALSE(bridge.Work(64, WM_WRITE)); // Both queued commands fail.
	ASSERT_TRUE(bridge.EndAudioBlock());
	ASSERT_TRUE(bridge.Ping());
	ASSERT_TRUE(bridge.LoadDll(BUZZ_TEST_BRIDGE_DIR "/BuzzTimingMachine.dll"));
	ASSERT_TRUE(bridge.InitMachine());
	bridge.BeginAudioBlock();
	for (int i = 0; i < 130; ++i)
		ASSERT_TRUE(bridge.SendMidiNote(0, 60, 127));
	std::vector<BridgeTickParam> large(600, {1000, NOTE_OFF});
	large.push_back({-1, 5292});
	ASSERT_TRUE(bridge.Tick(large)); // Oversized snapshot after queued MIDI.
	ASSERT_TRUE(bridge.Work(64, WM_WRITE));
	ASSERT_EQ(bridge.GetAudio()->outputLeft[1], -8192.f);
	ASSERT_TRUE(bridge.SendMidiNote(0, 60, 0));
	ASSERT_TRUE(bridge.EndAudioBlock()); // Flush even without a final Work.
	ASSERT_TRUE(bridge.Work(64, WM_WRITE));
	ASSERT_EQ(bridge.GetAudio()->outputLeft[1], 0.f);
	ASSERT_TRUE(bridge.Ping());
}
#endif

// Optional local benchmark. Keep wall-clock thresholds out of CI.
TEST(MachineTiming, CallbackBenchmark) {
	if (!std::getenv("BUZZ_BENCHMARK")) return;
	TimingProcessor processor;
	ASSERT_TRUE(processor.prepare(48000, 512));
	for (int size : {64, 512}) {
		for (int notes : {0, 4}) {
			Block block(size, 120.75);
			block.data.processMode = kRealtime;
			for (int i = 0; i < notes; ++i)
				block.note((2 * i + 1) * size / (2 * notes), i % 2 == 0);
			for (int i = 0; i < 256; ++i) processor.process(block.data);
			using Clock = std::chrono::steady_clock;
			std::vector<double> us(4096);
			int late = 0, fallback = 0;
			for (size_t i = 0; i < us.size();) {
				auto start = Clock::now();
				processor.process(block.data);
				double time = std::chrono::duration<double, std::micro>(Clock::now() - start).count();
				if (block.output.silenceFlags) {
					// Do not report fallback silence as a fast successful render.
					ASSERT_TRUE(++fallback < 1000);
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
					continue;
				}
				us[i++] = time;
				if (time > size * 1.e6 / 48000) ++late;
			}
			std::sort(us.begin(), us.end());
			std::printf("\n%d frames, %d events, us p50 %.2f p99 %.2f max %.2f late %d/%zu",
				size, notes, us[us.size()/2], us[us.size()*99/100], us.back(), late, us.size());
			std::printf(" fallback %d", fallback);
		}
	}
	std::printf("\n");
}
