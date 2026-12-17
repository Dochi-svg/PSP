// Copyright (c) 2012- PPSSPP Project.

// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, version 2.0 or later versions.

// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License 2.0 for more details.

// A copy of the GPL 2.0 should have been included with the program.
// If not, see http://www.gnu.org/licenses/

// Official git repository and contact information can be found at
// https://github.com/hrydgard/ppsspp and http://www.ppsspp.org/.

#include <atomic>
#include <mutex>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "Common/Common.h"
#include "Common/File/Path.h"
#include "Common/Serialize/Serializer.h"
#include "Common/Serialize/SerializeFuncs.h"
#include "Common/Data/Collections/FixedSizeQueue.h"
#include "Common/System/System.h"
#include "Common/Math/SIMDHeaders.h"
#include "Common/StringUtils.h"

#include "Core/Config.h"
#include "Core/CoreTiming.h"
#include "Core/MemMapHelpers.h"
#include "Core/Reporting.h"
#include "Core/System.h"
#include "Core/WaveFile.h"
#include "Core/ELF/ParamSFO.h"
#include "Core/HLE/sceKernelTime.h"
#include "Core/HLE/ErrorCodes.h"
#include "Core/HLE/HLE.h"
#include "Core/HLE/__sceAudio.h"
#include "Core/HLE/sceAudio.h"
#include "Core/HLE/sceKernel.h"
#include "Core/HLE/sceKernelThread.h"
#include "Core/HLE/sceKernelInterrupt.h"
#include "Core/HW/MeMMIO.h"
#include "Core/MIPS/MeCore.h"
#include "Core/Util/AudioFormat.h"

// Should be used to lock anything related to the outAudioQueue.
// atomic locks are used on the lock. TODO: make this lock-free
std::atomic_flag atomicLock_;

int eventAudioUpdate = -1;

// TODO: This is now useless and should be removed. Just scared of breaking states.
int eventHostAudioUpdate = -1;

int mixFrequency = 44100;
int srcFrequency = 0;

const int hwSampleRate = 44100;
const int hwBlockSize = 64;

static int audioIntervalCycles;
static int audioHostIntervalCycles;

static s32 *mixBuffer;
static s16 *clampedMixBuffer;
WaveFileWriter g_wave_writer;
static bool m_logAudio;

// Dump/replace audio per channel, on Android too.
//
// Every buffer a channel starts playing is identified by its address and a
// hash of its PCM data, and lives at
//   DIRECTORY_AUDIO/<discID>/ch1..ch8/<address>_<hash>.wav   (mixer channels)
//   DIRECTORY_AUDIO/<discID>/src/<address>_<hash>.wav        (SRC/Output2,
//                                                             usually BGM)
// Dump writes that file if it does not exist yet, so the folders show which
// channel carries BGM, which carries SFX, which carries voice. Replace
// plays the file with the same name instead of the game's buffer: edit a
// dumped file in place (or drop in your own WAV with that name) and it is
// heard in game, at the channel's own volume/mute, padded with silence or
// truncated to the buffer's length so game timing never shifts. Accepted
// replacement format: PCM16 or float32 WAV, mono or stereo, any sample
// rate (resampled to the channel rate).
//
// Note this identifies whole buffers as handed to sceAudio. A streaming
// sound (most BGM) arrives as many small buffers, so it dumps as many
// small files and replacing it means replacing each chunk; a one-shot SFX
// or voice line is a single buffer and a single file.
struct AudioChanReplace {
	std::shared_ptr<const std::vector<s16>> samples;  // stereo, channel rate
	bool identified = false;
};
static AudioChanReplace g_chanReplace[PSP_AUDIO_CHANNEL_MAX];
static AudioChanReplace g_srcReplace;
// key -> replacement samples, or null if there is no file for that buffer.
// Cached so a streaming channel does not hit the filesystem per chunk.
static std::map<std::string, std::shared_ptr<const std::vector<s16>>> g_replaceCache;
static std::set<std::string> g_dumpSeen;
static bool g_lastDumpAudio = false;
static bool g_lastAudioReplace = false;

static void __AudioDumpReplaceReset() {
	for (auto &state : g_chanReplace) {
		state.samples.reset();
		state.identified = false;
	}
	g_srcReplace.samples.reset();
	g_srcReplace.identified = false;
	g_replaceCache.clear();
	g_dumpSeen.clear();
}

static std::shared_ptr<const std::vector<s16>> __AudioLoadReplaceWav(const Path &path, int targetRate) {
	// OpenCFile, not fopen: on Android the memstick may be a content URI.
	FILE *f = File::OpenCFile(path, "rb");
	if (!f) {
		return nullptr;  // No replacement for this buffer. The normal case.
	}
	std::vector<u8> data;
	u8 buf[16384];
	size_t readBytes;
	while ((readBytes = fread(buf, 1, sizeof(buf), f)) > 0) {
		data.insert(data.end(), buf, buf + readBytes);
	}
	fclose(f);
	
	auto le16 = [](const u8 *p) -> u32 { return (u32)p[0] | ((u32)p[1] << 8); };
	auto le32 = [](const u8 *p) -> u32 { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); };
	u32 format = 0, channels = 0, sampleRate = 0, bits = 0;
	const u8 *samples = nullptr;
	size_t sampleBytes = 0;
	if (data.size() >= 44 && memcmp(data.data(), "RIFF", 4) == 0 && memcmp(data.data() + 8, "WAVE", 4) == 0) {
		size_t off = 12;
		while (off + 8 <= data.size()) {
			const u32 chunkSize = le32(&data[off + 4]);
			const u8 *chunk = &data[off + 8];
			const size_t avail = data.size() - (off + 8);
			if (memcmp(&data[off], "fmt ", 4) == 0 && chunkSize >= 16 && avail >= 16) {
				format = le16(chunk);
				channels = le16(chunk + 2);
				sampleRate = le32(chunk + 4);
				bits = le16(chunk + 14);
				if (format == 0xFFFE && chunkSize >= 40 && avail >= 40) {
					// WAVE_FORMAT_EXTENSIBLE: the real format is in the SubFormat GUID.
					format = le16(chunk + 24);
				}
			} else if (memcmp(&data[off], "data", 4) == 0) {
				samples = chunk;
				sampleBytes = std::min<size_t>(chunkSize, avail);
			}
			off += 8 + chunkSize + (chunkSize & 1);
		}
	}
	const bool supported = samples && channels >= 1 && sampleRate > 0 && targetRate > 0 &&
		((format == 1 && bits == 16) || (format == 3 && bits == 32));
	if (!supported) {
		ERROR_LOG(Log::sceAudio, "Replace audio: %s is not a PCM16/float32 WAV, playing game audio", path.c_str());
		return nullptr;
	}
	const size_t bytesPerFrame = channels * (bits / 8);
	const size_t framesIn = sampleBytes / bytesPerFrame;
	if (framesIn == 0) {
		return nullptr;
	}
	auto sampleAt = [&](size_t frame, u32 ch) -> int {
		if (ch >= channels) {
			ch = channels - 1;
		}
		const u8 *p = samples + (frame * channels + ch) * (bits / 8);
		if (format == 3) {
			float v;
			memcpy(&v, p, sizeof(v));
			return std::clamp((int)(v * 32767.0f), -32768, 32767);
		}
		const int v = (int)le16(p);
		return v >= 32768 ? v - 65536 : v;
	};
	const size_t framesOut = std::max<size_t>(1, framesIn * (size_t)targetRate / sampleRate);
	auto out = std::make_shared<std::vector<s16>>(framesOut * 2, 0);
	for (size_t i = 0; i < framesOut; i++) {
		const double srcPos = (double)i * sampleRate / targetRate;
		const size_t i0 = std::min<size_t>((size_t)srcPos, framesIn - 1);
		const size_t i1 = std::min(i0 + 1, framesIn - 1);
		const double frac = srcPos - (double)i0;
		for (u32 ch = 0; ch < 2; ch++) {
			const double v = sampleAt(i0, ch) * (1.0 - frac) + sampleAt(i1, ch) * frac;
			(*out)[i * 2 + ch] = (s16)std::clamp((int)v, -32768, 32767);
		}
	}
	INFO_LOG(Log::sceAudio, "Replace audio: %s (%d frames at %d Hz)", path.c_str(), (int)framesOut, targetRate);
	return out;
}

// Called when a channel starts a new buffer. Hashes the buffer, dumps it if
// asked and not seen before, and loads its replacement if one exists.
static void __AudioIdentifyBuffer(AudioChanReplace &state, const char *chanName, u32 address, u32 frames, bool mono, int sampleRate) {
	state.samples.reset();
	state.identified = true;
	if (!g_Config.bDumpAudio && !g_Config.bAudioReplace) {
		g_lastDumpAudio = false;
		g_lastAudioReplace = false;
		return;
	}
	// Toggling a switch back on re-checks the filesystem, so files added or
	// edited while the game runs are picked up.
	if (g_Config.bDumpAudio && !g_lastDumpAudio) {
		g_dumpSeen.clear();
	}
	if (g_Config.bAudioReplace && !g_lastAudioReplace) {
		g_replaceCache.clear();
	}
	g_lastDumpAudio = g_Config.bDumpAudio;
	g_lastAudioReplace = g_Config.bAudioReplace;
	
	const u32 stride = mono ? 2 : 4;
	if (address == 0 || frames == 0 || !Memory::IsValidRange(address, frames * stride)) {
		return;
	}
	const u8 *pcm = (const u8 *)Memory::GetPointerUnchecked(address);
	const size_t pcmBytes = (size_t)frames * stride;
	// FNV-1a 64 over the format, length and PCM bytes, so the same sound at
	// a different address or in a different format is a different file.
	u64 hash = 14695981039346656037ULL;
	auto mixHash = [&hash](u8 b) {
		hash ^= b;
		hash *= 1099511628211ULL;
	};
	mixHash(mono ? 1 : 2);
	for (int i = 0; i < 4; i++) {
		mixHash((u8)(frames >> (i * 8)));
	}
	for (size_t i = 0; i < pcmBytes; i++) {
		mixHash(pcm[i]);
	}
	std::string discID = g_paramSFO.GetDiscID();
	if (discID.empty()) {
		discID = "UNKNOWN";
	}
	const std::string rel = StringFromFormat("%s/%s/%08x_%016llx.wav", discID.c_str(), chanName, address, (unsigned long long)hash);
	const Path path = GetSysDirectory(DIRECTORY_AUDIO) / rel;
	
	if (g_Config.bDumpAudio && g_dumpSeen.insert(rel).second && !File::Exists(path)) {
		Path dir = GetSysDirectory(DIRECTORY_AUDIO);
		if (!File::Exists(dir)) {
			File::CreateDir(dir);
		}
		dir = dir / discID;
		if (!File::Exists(dir)) {
			File::CreateDir(dir);
		}
		dir = dir / chanName;
		if (!File::Exists(dir)) {
			File::CreateDir(dir);
		}
		// Create the file first, like the old mix recording did: on Android
		// the folder may be a SAF content URI where opening "wb" alone does
		// not create a document.
		File::CreateEmptyFile(path);
		const s16_le *src = (const s16_le *)pcm;
		std::vector<s16> stereo(frames * 2);
		for (u32 i = 0; i < frames; i++) {
			stereo[i * 2] = mono ? src[i] : src[i * 2];
			stereo[i * 2 + 1] = mono ? src[i] : src[i * 2 + 1];
		}
		WaveFileWriter writer;
		if (writer.Start(path, sampleRate)) {
			writer.AddStereoSamples(stereo.data(), frames);
			writer.Stop();
			INFO_LOG(Log::sceAudio, "Dump audio: %s (%d frames)", path.c_str(), (int)frames);
		}
	}
	if (g_Config.bAudioReplace) {
		const std::string cacheKey = rel + "@" + std::to_string(sampleRate);
		auto it = g_replaceCache.find(cacheKey);
		if (it == g_replaceCache.end()) {
			it = g_replaceCache.emplace(cacheKey, __AudioLoadReplaceWav(path, sampleRate)).first;
		}
		state.samples = it->second;
	}
}

static bool __AudioReplaceSample(const AudioChanReplace &state, u32 frame, int &l, int &r) {
	if (!state.samples || frame >= state.samples->size() / 2) {
		return false;
	}
	l = (*state.samples)[frame * 2];
	r = (*state.samples)[frame * 2 + 1];
	return true;
}

static void hleAudioUpdate(u64 userdata, int cyclesLate) {
	// Schedule the next cycle first.  __AudioUpdate() may consume cycles.
	CoreTiming::ScheduleEvent(audioIntervalCycles - cyclesLate, eventAudioUpdate, 0);

	__AudioUpdate();
}

static void hleHostAudioUpdate(u64 userdata, int cyclesLate) {
	CoreTiming::ScheduleEvent(audioHostIntervalCycles - cyclesLate, eventHostAudioUpdate, 0);
}

void __AudioCPUMHzChange() {
	audioIntervalCycles = (int)(usToCycles(1000000ULL) * hwBlockSize / hwSampleRate);

	// Soon to be removed.
	audioHostIntervalCycles = (int)(usToCycles(1000000ULL) * 512 / hwSampleRate);
}

// The mixer's DMA is still playing out the last block it was handed, which had samples in it.
// A buffer arriving then doesn't restart the DMA or get read early: it waits for the next block.
static bool mixerDMABusy;

void __AudioInit() {
	mixerDMABusy = false;
	System_AudioResetStatCounters();
	mixFrequency = 44100;
	srcFrequency = 0;

	__AudioCPUMHzChange();

	eventAudioUpdate = CoreTiming::RegisterEvent("AudioUpdate", &hleAudioUpdate);
	eventHostAudioUpdate = CoreTiming::RegisterEvent("AudioUpdateHost", &hleHostAudioUpdate);

	CoreTiming::ScheduleEvent(audioIntervalCycles, eventAudioUpdate, 0);
	CoreTiming::ScheduleEvent(audioHostIntervalCycles, eventHostAudioUpdate, 0);
	for (u32 i = 0; i < PSP_AUDIO_CHANNEL_MAX; i++) {
		g_audioChans[i].index = i;
		g_audioChans[i].clear();
	}
	g_audioSRC.clear();
	__AudioRoutingInit();
	audioInputInited = false;

	mixBuffer = new s32[hwBlockSize * 2];
	clampedMixBuffer = new s16[hwBlockSize * 2];
	memset(mixBuffer, 0, hwBlockSize * 2 * sizeof(s32));

	__AudioDumpReplaceReset();
	System_AudioClear();
}

void __AudioDoState(PointerWrap &p) {
	auto s = p.Section("sceAudio", 1, 5);
	if (!s)
		return;

	Do(p, eventAudioUpdate);
	CoreTiming::RestoreRegisterEvent(eventAudioUpdate, "AudioUpdate", &hleAudioUpdate);
	Do(p, eventHostAudioUpdate);
	CoreTiming::RestoreRegisterEvent(eventHostAudioUpdate, "AudioUpdateHost", &hleHostAudioUpdate);

	Do(p, mixFrequency);
	if (mixFrequency <= 0) {
		// The SRC mixer divides by it.
		mixFrequency = 44100;
	}
	if (s >= 2) {
		Do(p, srcFrequency);
	} else {
		// Assume that it was actually the SRC channel frequency.
		srcFrequency = mixFrequency;
		mixFrequency = 44100;
	}

	// Version 1 kept the whole mixed output queue here, and version 2 replaced it with an empty
	// "resampler" section that never held anything. Version 3 drops that too. Either way the
	// contents go in the bin: the backend is cleared and the game refills it within a block.
	if (s == 2) {
		auto resampler = p.Section("resampler", 1);
	} else if (s < 2) {
		FixedSizeQueue<s16, 512 * 16> outAudioQueue;
		outAudioQueue.DoState(p);
	}
	if (p.mode == p.MODE_READ) {
		System_AudioClear();
	}

	// Before v3 the SRC channel was a ninth entry in this array rather than its own thing, so
	// older states carry one extra record here.
	int chanCount = ARRAY_SIZE(g_audioChans);
	Do(p, chanCount);
	const int expected = s >= 3 ? (int)ARRAY_SIZE(g_audioChans) : (int)ARRAY_SIZE(g_audioChans) + 1;
	if (chanCount != expected) {
		ERROR_LOG(Log::sceAudio, "Savestate failure: different number of audio channels.");
		p.SetError(p.ERROR_FAILURE);
		return;
	}
	for (int i = 0; i < chanCount; ++i) {
		if (i < (int)ARRAY_SIZE(g_audioChans)) {
			g_audioChans[i].index = i;
			g_audioChans[i].DoState(p);
		} else {
			// The ninth entry is the SRC channel in its old shape. Its queued audio is the old
			// sample-ring format and can't be converted, but what reserve agreed on carries
			// over - throwing that away is what leaves Output2 unreserved after the load.
			AudioChannel old;
			old.index = i;
			old.DoState(p);
			if (p.mode == p.MODE_READ) {
				g_audioSRC.clear();
				g_audioSRC.reserved = old.reserved;
				g_audioSRC.sampleCount = old.sampleCount;
				g_audioSRC.leftVolume = old.leftVolume;
				g_audioSRC.rightVolume = old.rightVolume;
				g_audioSRC.format = old.format;
			}
		}
	}

	if (s >= 3) {
		g_audioSRC.DoState(p);
		__AudioRoutingDoState(p);
	}
	if (s >= 4) {
		Do(p, mixerDMABusy);
	} else {
		mixerDMABusy = false;
	}
	if (s >= 5) {
		Do(p, audioInputInited);
	} else {
		// A game that was already capturing had initialized it.
		audioInputInited = true;
	}
	// For older states the routing modes were read back once per channel, above.

	__AudioCPUMHzChange();
}

void __AudioShutdown() {
	delete [] mixBuffer;
	delete [] clampedMixBuffer;

	mixBuffer = 0;
	for (u32 i = 0; i < PSP_AUDIO_CHANNEL_MAX; i++) {
		g_audioChans[i].index = i;
		g_audioChans[i].clear();
	}
	g_audioSRC.clear();

	if (m_logAudio) {
		__StopLogAudio();
	}
	__AudioDumpReplaceReset();
}

// The audio driver never copies a buffer on the way in. It stores the pointer, and its mixer
// thread reads 64 samples straight out of the game's memory every DMA block, walking
// sampleAddress forward until the buffer is spent. Everything below follows that shape; see
// docs/sceAudio.md for the behavior this is modelled on.

// Unity gain on the PSP is 0x8000. Accumulate at full width and clamp once at the end, the way
// the driver's 32-bit mix accumulator does, rather than clamping each channel separately.
// 64-bit because the SRC channel accepts volumes up to 0xFFFFF, which overflows a 32-bit
// product against a full-scale sample.
static inline int ApplyChannelVolume(int sample, int vol) {
	return (int)(((s64)sample * vol) >> 15);
}

// Set while __AudioUpdate is running, so a buffer accepted from inside it - the retry a parked
// thread gets when its predecessor finishes - doesn't try to start the DMA again.
static bool audioMixing;
// Set while that mixing is happening underneath a syscall rather than from the timing event.
static bool audioMixingInSyscall;

// Switching threads is fine from the timing event, but not from inside an output call: the
// syscall's return value is written after the call body runs, so a context switch here would
// put it in the wrong thread's registers. hleReSchedule defers to after the syscall instead.
static void __AudioReScheduleAfterWake() {
	if (audioMixingInSyscall) {
		hleReSchedule("audio drain");
	} else {
		__KernelReSchedule("audio drain");
	}
}

// Only channels 0-7. The SRC channel is on its own DMA that the mixer never touches, so the
// two start independently of each other. See mixerDMABusy for the block after the last one.
static bool __AudioAnyChannelPlaying() {
	for (const AudioChannel &chan : g_audioChans) {
		if (chan.sampleAddress != 0) {
			return true;
		}
	}
	return false;
}

// The driver starts the mixer's DMA the moment the first buffer arrives, and its mixer thread -
// which outranks whoever called - immediately fills a block from it. So the first 64 samples
// are gone before the output call has returned, and a channel reserved for exactly 64 samples
// is free again right away. Re-phasing the mix event to the buffer's arrival reproduces that
// and costs nothing: the interval, and so the sample rate, is unchanged.
static void __AudioStartMixerDMA() {
	if (audioMixing) {
		return;
	}
	// A mixer output is cheap - well under 10us - except for this one, which brings the DMA and
	// the codec up and costs over 100us on hardware.
	hleEatCycles(25000);
	CoreTiming::UnscheduleEvent(eventAudioUpdate, 0);
	audioMixingInSyscall = true;
	__AudioUpdate();
	audioMixingInSyscall = false;
	CoreTiming::ScheduleEvent(audioIntervalCycles, eventAudioUpdate, 0);
}

// The SRC channel's DMA also starts when its first buffer arrives, but it feeds the codec
// directly rather than going through the mixer, so nothing is read early - only the phase moves.
// Without this the buffer would retire somewhere in the next 1.5ms depending on where the mix
// event happened to be, and a game polling sceAudioOutput2GetRestSample would see a different
// answer every run. Only safe to do while no mixer channel is playing, since the two share one
// event here and the mixer's phase is the one that has samples riding on it.
static void __AudioStartSRCDMA() {
	if (audioMixing || __AudioAnyChannelPlaying()) {
		return;
	}
	CoreTiming::UnscheduleEvent(eventAudioUpdate, 0);
	CoreTiming::ScheduleEvent(audioIntervalCycles, eventAudioUpdate, 0);
}

// The mixer thread mixes one 64-sample block per DMA completion, and outranks the game's threads.
// A buffer handed over while the DMA is idle starts it, so the mixer wakes at once and mixes the
// first block before the caller runs again: that block is read now. Otherwise the first read is at
// the next DMA completion, up to a block (1.45ms) later, and comes from memory as it is then.
// Prince of Persia: Revelations relies on that: it outputs the same buffer over and over, and
// rewrites it with the next 1024 samples as soon as the blocking call returns. The start read at
// the handover was the previous contents, two clicks per buffer.
static void __AudioLatchFirstBlock(AudioPrefetch &prefetch, u32 samplePtr, u32 numSamples, bool mono, bool startsDMA) {
	if (startsDMA) {
		prefetch.Latch(samplePtr, numSamples, AudioPrefetch::MIXER_SAMPLES, mono);
	} else {
		prefetch.Clear();
	}
}

u32 __AudioEnqueue(AudioChannel &chan, u32 samplePtr, int leftVol, int rightVol) {
	if (!chan.reserved) {
		return SCE_ERROR_AUDIO_CHANNEL_NOT_INIT;
	}
	// One buffer slot per channel, with no queue behind it.
	if (chan.sampleAddress != 0) {
		return SCE_ERROR_AUDIO_CHANNEL_BUSY;
	}

	chan.remainingSamples = chan.sampleCount;
	if (leftVol >= 0) {
		chan.leftVolume = leftVol;
	}
	if (rightVol >= 0) {
		chan.rightVolume = rightVol;
	}
	// Handing over a buffer while nothing was playing is what starts the DMA.
	const bool startsDMA = samplePtr != 0 && !__AudioAnyChannelPlaying() && !mixerDMABusy;
	// A null pointer is accepted and leaves the channel idle, but still counts as a buffer's
	// worth of remaining samples - which is the one case where the two rest-length calls
	// disagree with each other.
	chan.sampleAddress = samplePtr;
	chan.bufferAddress = samplePtr;
	__AudioLatchFirstBlock(chan.prefetch, samplePtr, chan.sampleCount, chan.format == PSP_AUDIO_FORMAT_MONO, startsDMA);
	if (startsDMA) {
		__AudioStartMixerDMA();
	}
	return chan.sampleCount;
}

void __AudioEnqueueOneshot(AudioChannel &chan, u32 samplePtr, u32 sampleCount, u32 format, int leftVol, int rightVol) {
	// No reservation and no busy check - handing a channel a second one while the first is
	// still playing simply replaces it. sampleCount deliberately stays zero on the channel,
	// which is what lets it go back to being free once the buffer runs out.
	chan.format = format;
	chan.leftVolume = leftVol;
	chan.rightVolume = rightVol;
	chan.remainingSamples = sampleCount;

	const bool startsDMA = samplePtr != 0 && !__AudioAnyChannelPlaying() && !mixerDMABusy;
	chan.sampleAddress = samplePtr;
	chan.bufferAddress = samplePtr;
	__AudioLatchFirstBlock(chan.prefetch, samplePtr, sampleCount, format == PSP_AUDIO_FORMAT_MONO, startsDMA);
	if (startsDMA) {
		__AudioStartMixerDMA();
	}
}

u32 __AudioEnqueueBlocking(AudioChannel &chan, u32 samplePtr, int leftVol, int rightVol) {
	u32 result = __AudioEnqueue(chan, samplePtr, leftVol, rightVol);
	if (result != SCE_ERROR_AUDIO_CHANNEL_BUSY) {
		return result;
	}

	// The driver keeps a single "a thread is waiting" flag per channel, so the second thread
	// to arrive is turned away rather than lining up behind the first. A game that runs a
	// movie thread and a sound-effect thread over one channel depends on being told this -
	// blocking it instead makes the two take turns and halves the movie's audio rate.
	if (chan.waitingThread != 0) {
		return SCE_ERROR_AUDIO_CHANNEL_BUSY;
	}
	// The event flag wait fails at once with interrupts or dispatch disabled, or inside an
	// interrupt. The driver returns that error without clearing the waiting flag it set, which
	// leaves the channel busy for good (audio.prx, sceAudioOutputBlocking). That's deliberately not
	// emulated: whether the channel was busy at that moment is timing, and a small difference in
	// ours would drop a channel for the rest of the game where hardware wouldn't.
	if (__IsInInterrupt() || !__KernelIsDispatchEnabled()) {
		return __IsInInterrupt() ? SCE_KERNEL_ERROR_ILLEGAL_CONTEXT : SCE_KERNEL_ERROR_CAN_NOT_WAIT;
	}

	chan.waitingThread = __KernelGetCurThread();
	chan.waitingAddress = samplePtr;
	chan.waitingLeftVolume = leftVol;
	chan.waitingRightVolume = rightVol;
	// __AudioChannelFinished retries the enqueue and supplies the real return value.
	__KernelWaitCurThread(WAITTYPE_AUDIOCHANNEL, (SceUID)chan.index + 1, chan.sampleCount, 0, false, "blocking audio");
	return chan.sampleCount;
}

// The buffer ran out - the driver's mixer would set this channel's bit in its event flag here.
static bool __AudioChannelFinished(AudioChannel &chan) {
	chan.sampleAddress = 0;
	chan.remainingSamples = 0;
	if (chan.waitingThread == 0) {
		return false;
	}

	const SceUID threadID = chan.waitingThread;
	chan.waitingThread = 0;

	u32 error;
	if (__KernelGetWaitID(threadID, WAITTYPE_AUDIOCHANNEL, error) == 0) {
		// It stopped waiting on its own - deleted, or the wait was cancelled.
		return false;
	}

	__KernelResumeThreadFromWait(threadID, __AudioEnqueue(chan, chan.waitingAddress, chan.waitingLeftVolume, chan.waitingRightVolume));
	return true;
}

// Measured on hardware with tests/audio/blocking/overhead. Every SRC output ends up querying
// the codec, which costs upwards of 100us, whether it armed a buffer, found the channel
// unreserved, or did nothing at all. The one shortcut is a channel with both descriptors
// already armed, which lands in the 30-100us range instead.
int __AudioSRCCallCycles(const AudioSRCChannel &chan) {
	return chan.Full() ? 10000 : 25000;
}

// The SRC DMA transfers ahead of the audio being heard (a descriptor retires about 100us before
// its last sample plays), so by the time a game is woken for the next buffer, the start of the one
// now playing is already out of memory. Games that mix in software can rely on that, writing a few
// samples past the end of the buffer they refill, onto the start of the other one, which is
// playing. The mixer channels are read ahead only when a buffer starts the DMA, see
// __AudioLatchFirstBlock.
void AudioPrefetch::Latch(u32 address, u32 numSamples, u32 maxSamples, bool mono) {
	count = 0;
	const u32 stride = mono ? 2 : 4;
	const u32 n = std::min(std::min(numSamples, maxSamples), MIXER_SAMPLES);
	if (address == 0 || !Memory::IsValidRange(address, n * stride)) {
		return;
	}
	const s16_le *src = (const s16_le *)Memory::GetPointerUnchecked(address);
	for (u32 s = 0; s < n; s++) {
		samples[s * 2] = mono ? src[s] : src[s * 2];
		samples[s * 2 + 1] = mono ? src[s] : src[s * 2 + 1];
	}
	count = n;
}

static void __AudioSRCPrefetch(AudioSRCChannel &chan) {
	if (chan.bufferCount == 0) {
		chan.prefetch.Clear();
		return;
	}
	chan.prefetch.Latch(chan.buffers[0].address, chan.buffers[0].samples, AudioPrefetch::SRC_SAMPLES, chan.format == PSP_AUDIO_FORMAT_MONO);
}

// Reads one sample of a pending buffer, from the prefetch if the DMA has already taken it.
static bool __AudioSRCReadSample(const AudioSRCChannel &chan, int bufIndex, u32 index, int &l, int &r) {
	if (bufIndex == 0 && index < chan.prefetch.count) {
		l = chan.prefetch.samples[index * 2];
		r = chan.prefetch.samples[index * 2 + 1];
		return true;
	}
	const bool mono = chan.format == PSP_AUDIO_FORMAT_MONO;
	const u32 stride = mono ? 2 : 4;
	const u32 addr = chan.buffers[bufIndex].address + index * stride;
	if (chan.buffers[bufIndex].address == 0 || !Memory::IsValidRange(addr, stride)) {
		return false;
	}
	const s16_le *src = (const s16_le *)Memory::GetPointerUnchecked(addr);
	l = src[0];
	r = mono ? l : src[1];
	return true;
}

u32 __AudioSRCEnqueueBlocking(AudioSRCChannel &chan, u32 samplePtr, int vol) {
	if (!chan.reserved) {
		return SCE_ERROR_AUDIO_CHANNEL_NOT_RESERVED;
	}
	// Two DMA descriptors, so two buffers fit. The third caller is refused outright - unlike
	// the mixer channels it does not even get the chance to wait for a slot.
	if (chan.Full()) {
		return SCE_ERROR_AUDIO_CHANNEL_BUSY;
	}

	u32 result = 0;
	if (samplePtr != 0) {
		// The volume rides along with a buffer, so a null pointer leaves it alone. A negative
		// one means the same thing.
		if (vol >= 0) {
			chan.leftVolume = vol;
			chan.rightVolume = vol;
		}
		const bool wasIdle = chan.bufferCount == 0;
		if (wasIdle) {
			// Starting the DMA signals a completion by itself, which is why the first
			// output after an idle stretch returns without blocking.
			chan.completion = true;
			chan.playedSamples = 0;
			chan.frac = 0;
		}
		chan.buffers[chan.bufferCount].address = samplePtr;
		chan.buffers[chan.bufferCount].samples = chan.sampleCount;
		chan.bufferCount++;
		result = chan.sampleCount;
		if (wasIdle) {
			__AudioSRCPrefetch(chan);
			__AudioStartSRCDMA();
		}
	} else if (chan.bufferCount == 0) {
		// Nothing playing and nothing handed over, so there is no completion to wait for.
		return 0;
	}

	// The event flag wait refuses before looking at the flag, so even a completion that's
	// already there isn't taken - the buffer stays armed and the error comes back.
	if (__IsInInterrupt()) {
		return SCE_KERNEL_ERROR_ILLEGAL_CONTEXT;
	}
	if (!__KernelIsDispatchEnabled()) {
		return SCE_KERNEL_ERROR_CAN_NOT_WAIT;
	}
	if (chan.completion) {
		chan.completion = false;
		return result;
	}

	chan.waitingThreads.push_back(__KernelGetCurThread());
	__KernelWaitCurThread(WAITTYPE_AUDIOCHANNEL, PSP_AUDIO_SRC_WAIT_ID, result, 0, false, "blocking audio");
	return result;
}

void __AudioSRCSignal(AudioSRCChannel &chan) {
	chan.completion = true;
}

// One of the two SRC buffers finished playing.
static bool __AudioSRCCompleted(AudioSRCChannel &chan) {
	// Threads that gave up on their own are dropped rather than counted as woken, so a
	// completion is never spent on one - the next real waiter, or the flag, gets it.
	while (!chan.waitingThreads.empty()) {
		const SceUID threadID = chan.waitingThreads.front();
		chan.waitingThreads.erase(chan.waitingThreads.begin());

		u32 error;
		if (__KernelGetWaitID(threadID, WAITTYPE_AUDIOCHANNEL, error) != 0) {
			__KernelResumeThreadFromWait(threadID, __KernelGetWaitValue(threadID, error));
			return true;
		}
	}

	// Nobody is listening, so the completion sits there for the next caller to consume.
	chan.completion = true;
	return false;
}

void __AudioWakeThreads(AudioSRCChannel &chan, int result) {
	bool woke = false;
	for (SceUID threadID : chan.waitingThreads) {
		u32 error;
		if (__KernelGetWaitID(threadID, WAITTYPE_AUDIOCHANNEL, error) != 0) {
			__KernelResumeThreadFromWait(threadID, result);
			woke = true;
		}
	}
	chan.waitingThreads.clear();

	if (woke) {
		// Only ever called from one of the release calls, so always inside a syscall.
		hleReSchedule("audio drain");
	}
}

void __AudioSetOutputFrequency(int freq) {
	if (freq != 44100) {
		WARN_LOG_REPORT(Log::sceAudio, "Switching audio frequency to %i", freq);
	} else {
		DEBUG_LOG(Log::sceAudio, "Switching audio frequency to %i", freq);
	}
	mixFrequency = freq;
}

void __AudioSetSRCFrequency(int freq) {
	srcFrequency = freq;
}

// Mixes one block from a mixer channel, reading straight out of the game's buffer.
static bool __AudioMixChannel(AudioChannel &chan) {
	if (chan.sampleAddress == 0) {
		// Idle, or holding the remaining count from a null-pointer output.
		return false;
	}
	if (chan.remainingSamples == 0) {
		// Can't happen from the API, since a channel is never reserved for zero samples, but a
		// savestate could say otherwise - and left alone the channel would read as busy for
		// ever, which is silence the game can't recover from.
		return __AudioChannelFinished(chan);
	}

	const u32 count = std::min(chan.remainingSamples, (u32)hwBlockSize);
	const bool mono = chan.format == PSP_AUDIO_FORMAT_MONO;
	const u32 stride = mono ? 2 : 4;
	const u32 played = chan.bufferAddress != 0 ? (chan.sampleAddress - chan.bufferAddress) / stride : 0;
	AudioChanReplace &replace = g_chanReplace[chan.index];
	if (chan.sampleAddress == chan.bufferAddress && chan.bufferAddress != 0) {
		// First block of a new buffer: this is the data that is about to
		// play, so this is where it gets its address_hash name.
		char chanName[8];
		snprintf(chanName, sizeof(chanName), "ch%d", (int)chan.index + 1);
		__AudioIdentifyBuffer(replace, chanName, chan.bufferAddress, chan.remainingSamples, mono, hwSampleRate);
	}
	
	// The samples are consumed either way; muting only drops them on the floor.
	if (!chan.mute && Memory::IsValidRange(chan.sampleAddress, count * stride)) {
		const int leftVol = chan.leftVolume;
		const int rightVol = chan.rightVolume;
		if (replace.samples) {
			for (u32 s = 0; s < count; s++) {
				int l = 0, r = 0;
				__AudioReplaceSample(replace, played + s, l, r);
				mixBuffer[s * 2] += ApplyChannelVolume(l, leftVol);
				mixBuffer[s * 2 + 1] += ApplyChannelVolume(r, rightVol);
			}
		} else {
			const s16_le *src = (const s16_le *)Memory::GetPointerUnchecked(chan.sampleAddress);
			// The start of the buffer was read when it became current.
			u32 s = 0;
			for (; s < count && played + s < chan.prefetch.count; s++) {
				mixBuffer[s * 2] += ApplyChannelVolume(chan.prefetch.samples[(played + s) * 2], leftVol);
				mixBuffer[s * 2 + 1] += ApplyChannelVolume(chan.prefetch.samples[(played + s) * 2 + 1], rightVol);
			}
			if (mono) {
				// A mono channel reads the same sample into both sides, which is how the
				// hardware expands it - there is no separate mono path in the mixer.
				for (; s < count; s++) {
					const s16 sample = src[s];
					mixBuffer[s * 2] += ApplyChannelVolume(sample, leftVol);
					mixBuffer[s * 2 + 1] += ApplyChannelVolume(sample, rightVol);
				}
			} else {
				for (; s < count; s++) {
					mixBuffer[s * 2] += ApplyChannelVolume(src[s * 2], leftVol);
					mixBuffer[s * 2 + 1] += ApplyChannelVolume(src[s * 2 + 1], rightVol);
				}
			}
		}
	}
	
	chan.sampleAddress += count * stride;
	chan.remainingSamples -= count;
	if (chan.remainingSamples == 0) {
		return __AudioChannelFinished(chan);
	}
	return false;
}

// Channel 8 never reaches the mixer on hardware - the DMA feeds the codec directly and the
// codec resamples. Model that as a read straight through the pending buffers at the ratio
// between the reserved frequency and the output rate.
static bool __AudioMixSRC(AudioSRCChannel &chan) {
	if (chan.bufferCount == 0) {
		return false;
	}

	// Zero means "whatever the output is running at", so no conversion.
	const int inRate = srcFrequency != 0 ? srcFrequency : mixFrequency;
	const u32 ratio = (u32)(((u64)(u32)inRate << 16) / (u32)mixFrequency);
	// At the output rate the fraction never moves off zero, so there is nothing to interpolate.
	const bool resampling = ratio != 0x10000;
	const int leftVol = chan.leftVolume;
	const int rightVol = chan.rightVolume;

	bool woke = false;
	for (int out = 0; out < hwBlockSize; out++) {
		if (chan.bufferCount == 0) {
			// Underrun. The rest of the block stays silent, like a descriptor the game
			// never got around to arming.
			break;
		}

		if (chan.playedSamples == 0 && !g_srcReplace.identified && chan.buffers[0].address != 0) {
			__AudioIdentifyBuffer(g_srcReplace, "src", chan.buffers[0].address, chan.buffers[0].samples,
				chan.format == PSP_AUDIO_FORMAT_MONO, inRate);
		}
		int l0, r0;
		const bool replaced = !chan.mute && __AudioReplaceSample(g_srcReplace, chan.playedSamples, l0, r0);
		if (!chan.mute && (replaced || __AudioSRCReadSample(chan, 0, chan.playedSamples, l0, r0))) {
			int l1 = l0;
			int r1 = r0;
			if (resampling) {
				if (replaced) {
					__AudioReplaceSample(g_srcReplace, chan.playedSamples + 1, l1, r1);
				} else if (chan.playedSamples + 1 < chan.buffers[0].samples) {
					// Interpolate against the sample after this one. At the end of a buffer that
					// is the start of the next, since the codec reads the two descriptors as one
					// unbroken stream - holding the last sample instead would tick at every join.
					__AudioSRCReadSample(chan, 0, chan.playedSamples + 1, l1, r1);
				} else if (chan.bufferCount > 1) {
					__AudioSRCReadSample(chan, 1, 0, l1, r1);
				}
			}
			// 15 bits of fraction, not 16 - a full 16 would overflow the product against a
			// full-scale difference.
			const int frac = (int)(chan.frac >> 1);
			mixBuffer[out * 2] += ApplyChannelVolume(l0 + (((l1 - l0) * frac) >> 15), leftVol);
			mixBuffer[out * 2 + 1] += ApplyChannelVolume(r0 + (((r1 - r0) * frac) >> 15), rightVol);
		}

		chan.frac += ratio;
		u32 step = chan.frac >> 16;
		chan.frac &= 0xFFFF;
		while (step > 0 && chan.bufferCount > 0) {
			const u32 take = std::min(step, chan.buffers[0].samples - chan.playedSamples);
			chan.playedSamples += take;
			step -= take;
			if (chan.playedSamples >= chan.buffers[0].samples) {
				chan.buffers[0] = chan.buffers[1];
				chan.bufferCount--;
				chan.playedSamples = 0;
				// Next buffer gets its own address_hash identity.
				g_srcReplace.samples.reset();
				g_srcReplace.identified = false;
				__AudioSRCPrefetch(chan);
				woke |= __AudioSRCCompleted(chan);
			}
		}
	}
	return woke;
}

// Mix samples from the various audio channels into a single sample queue, managed by the backend implementation.
void __AudioUpdate(bool resetRecording) {
	// AUDIO throttle doesn't really work on the PSP since the mixing intervals are so closely tied
	// to the CPU. Much better to throttle the frame rate on frame display and just throw away audio
	// if the buffer somehow gets full.
	memset(mixBuffer, 0, hwBlockSize * 2 * sizeof(s32));
	if (resetRecording) {
		// Savestate load: buffers in flight are re-identified when they next
		// start, and edited replacement files are re-read.
		__AudioDumpReplaceReset();
	}
	audioMixing = true;
	mixerDMABusy = __AudioAnyChannelPlaying();
	bool woke = false;
	for (AudioChannel &chan : g_audioChans) {
		// Deliberately not gated on `reserved`: sceAudioChRelease only clears the
		// reservation, and a buffer already in flight keeps playing out.
		woke |= __AudioMixChannel(chan);
	}
	woke |= __AudioMixSRC(g_audioSRC);
	// What the ME played through the audio block (the PS1 emulator's sound).
	if (MeCore::g_meState) {
		MeMMIO::AudioMix(mixBuffer, hwBlockSize);
	}
	audioMixing = false;

	if (g_Config.bEnableSound) {
		float multiplier = Volume100ToMultiplier(std::clamp(g_Config.iGameVolume, 0, VOLUMEHI_FULL));
		if (PSP_CoreParameter().fpsLimit != FPSLimit::NORMAL || PSP_CoreParameter().fastForward) {
			if (g_Config.iAltSpeedVolume != -1) {
				// Multiply in the alt speed volume instead of replacing like before.
				multiplier *= Volume100ToMultiplier(g_Config.iAltSpeedVolume);
			}
		}

		System_AudioPushSamples(mixBuffer, hwBlockSize, multiplier);
	}

	// Only once the block is out. Rescheduling runs any due events, and when this tick was late
	// that includes the next one, which would mix over mixBuffer before it was pushed - playing
	// the next block twice and dropping this one.
	if (woke) {
		__AudioReScheduleAfterWake();
	}
}

void __StartLogAudio(const Path& filename) {
	if (!m_logAudio) {
		if (!g_wave_writer.Start(filename, 44100)) {
			// Start() logs the reason. Leave m_logAudio false, or every mixed block from here on
			// would hand samples to a closed file - and turn the setting off too, since otherwise
			// the caller below retries this (creating the file, opening it) once per block.
			ERROR_LOG(Log::sceAudio, "Failed to start audio logging, disabling it");
			g_Config.bDumpAudio = false;
			return;
		}
		m_logAudio = true;
		g_wave_writer.SetSkipSilence(false);
		NOTICE_LOG(Log::sceAudio, "Starting Audio logging");
	} else {
		WARN_LOG(Log::sceAudio, "Audio logging has already been started");
	}
}

void __StopLogAudio() {
	if (m_logAudio)	{
		m_logAudio = false;
		g_wave_writer.Stop();
		NOTICE_LOG(Log::sceAudio, "Stopping Audio logging");
	} else {
		WARN_LOG(Log::sceAudio, "Audio logging has already been stopped");
	}
}

void WAVDump::Reset() {
	__AudioUpdate(true);
}
