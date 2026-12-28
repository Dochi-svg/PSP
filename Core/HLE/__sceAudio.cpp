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
#include <cmath>
#include <cstdlib>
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

// Dump/replace audio per channel, segmented, on Android too.
//
// A segment starts when a channel sounds after silence and closes after
// 2 s of silence, so streaming BGM is one file per song instead of one
// file per buffer. Files sit flat in DIRECTORY_AUDIO, distinguished only
// by name: <discID>_ch<1-9>_<hash8>.wav, where ch9 is SRC/Output2 and
// hash8 is FNV-1a 32 over the segment's first block. Which channel a game
// uses for BGM, SFX and voice is then visible from the names. Finished
// segments are deduplicated by an energy fingerprint: over 95% similar
// to an earlier dump on the same channel and the new file is discarded.
// Replace plays <discID>_ch<1-9>_<hash8>.pcm, raw s16le stereo 44100 Hz,
// from the segment start (a same-named .wav is accepted as fallback).
// Silence needed to close a segment: 2 s at 44100 Hz, so speech pauses stay in one file.
static const int kAudioSilenceCloseFrames = 88200;
struct AudioSegment {
	bool active = false;
	bool fedThisBlock = false;
	u32 hash = 0;
	int silenceFrames = 0;
	std::vector<s16> pcm;  // stereo 44100 Hz
	std::shared_ptr<const std::vector<s16>> replace;
	size_t replaceCursor = 0;
};
static AudioSegment g_segments[PSP_AUDIO_CHANNEL_MAX + 1];
static std::map<std::string, std::shared_ptr<const std::vector<s16>>> g_replaceCache;
static bool g_lastAudioReplace = false;
static void __AudioCloseSegment(int index);
static void __AudioDumpReplaceReset() {
	for (int i = 0; i < (int)ARRAY_SIZE(g_segments); i++) {
		__AudioCloseSegment(i);
	}
	g_replaceCache.clear();
}
static std::string __AudioDiscID() {
	std::string discID = g_paramSFO.GetDiscID();
	return discID.empty() ? "UNKNOWN" : discID;
}
static std::string __AudioSegmentBase(int index, u32 hash) {
	return StringFromFormat("%s_ch%d_%08x", __AudioDiscID().c_str(), index + 1, hash);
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

static std::shared_ptr<const std::vector<s16>> __AudioLoadReplacePcm(const Path &path) {
	FILE *f = File::OpenCFile(path, "rb");
	if (!f) {
		return nullptr;
	}
	auto out = std::make_shared<std::vector<s16>>();
	u8 buf[16384];
	size_t readBytes;
	while ((readBytes = fread(buf, 1, sizeof(buf), f)) > 0) {
		for (size_t i = 0; i + 1 < readBytes; i += 2) {
			out->push_back((s16)((u32)buf[i] | ((u32)buf[i + 1] << 8)));
		}
	}
	fclose(f);
	if (out->size() < 2) {
		return nullptr;
	}
	INFO_LOG(Log::sceAudio, "Replace audio: %s (%d frames PCM s16le)", path.c_str(), (int)(out->size() / 2));
	return out;
}

// Energy fingerprint: log RMS per window, mean removed. Short segments
// (SFX, voice) use 10 ms windows: at 100 ms a sound under 200 ms would
// have one or two values, whose correlation is meaningless and which
// therefore never deduplicated.
static std::vector<float> __AudioFingerprint(const std::vector<s16> &pcm) {
	const size_t window = pcm.size() / 2 > 44100 ? 4410 : 441;
	std::vector<float> fp;
	for (size_t start = 0; start < pcm.size() / 2; start += window) {
		double sum = 0;
		size_t count = 0;
		for (size_t i = start; i < std::min(start + window, pcm.size() / 2); i++) {
			double v = ((double)pcm[i * 2] + pcm[i * 2 + 1]) * 0.5 / 32768.0;
			sum += v * v;
			count++;
		}
		fp.push_back((float)log10(sqrt(sum / std::max<size_t>(count, 1)) + 1e-6));
	}
	double mean = 0;
	for (float v : fp) mean += v;
	if (!fp.empty()) mean /= fp.size();
	for (float &v : fp) v -= (float)mean;
	return fp;
}
static float __AudioFingerprintSimilarity(const std::vector<float> &a, const std::vector<float> &b) {
	if (a.empty() || b.empty()) return 0;
	float ratio = (float)std::min(a.size(), b.size()) / (float)std::max(a.size(), b.size());
	if (ratio < 0.95f) return 0;
	double dot = 0, na = 0, nb = 0;
	for (size_t i = 0; i < std::min(a.size(), b.size()); i++) {
		dot += a[i] * b[i];
		na += a[i] * a[i];
		nb += b[i] * b[i];
	}
	if (na <= 0 || nb <= 0) return 0;
	return (float)(dot / sqrt(na * nb));
}

// Registry of dumped fingerprints, one line per file in
// DIRECTORY_AUDIO/<discID>_fingerprints.txt: name v v v...
static std::map<std::string, std::vector<float>> g_fingerprints;
static std::string g_fingerprintsDisc;
static Path __AudioFingerprintPath() {
	return GetSysDirectory(DIRECTORY_AUDIO) / (__AudioDiscID() + "_fingerprints.txt");
}
static void __AudioLoadFingerprints() {
	// Reload when the game changes, or the second game's registry file
	// would never be read and its dumps would duplicate across sessions.
	if (g_fingerprintsDisc == __AudioDiscID()) return;
	g_fingerprintsDisc = __AudioDiscID();
	g_fingerprints.clear();
	FILE *f = File::OpenCFile(__AudioFingerprintPath(), "rb");
	if (!f) return;
	char line[65536];
	while (fgets(line, sizeof(line), f)) {
		char *save = nullptr;
		char *name = strtok_r(line, " \t\r\n", &save);
		if (!name) continue;
		std::vector<float> fp;
		while (char *tok = strtok_r(nullptr, " \t\r\n", &save)) {
			fp.push_back(strtof(tok, nullptr));
		}
		if (!fp.empty()) g_fingerprints[name] = fp;
	}
	fclose(f);
}

static void __AudioCloseSegment(int index) {
	AudioSegment &seg = g_segments[index];
	if (!seg.active) return;
	seg.active = false;
	seg.replace.reset();
	seg.replaceCursor = 0;
	// Trim trailing silence.
	size_t frames = seg.pcm.size() / 2;
	if (seg.silenceFrames > 0 && (size_t)seg.silenceFrames < frames) {
		frames -= seg.silenceFrames;
		seg.pcm.resize(frames * 2);
	}
	seg.silenceFrames = 0;
	if (!g_Config.bDumpAudio || frames < 256) {
		seg.pcm.clear();
		return;
	}
	const std::string base = __AudioSegmentBase(index, seg.hash);
	const Path path = GetSysDirectory(DIRECTORY_AUDIO) / (base + ".wav");
	std::vector<float> fp = __AudioFingerprint(seg.pcm);
	__AudioLoadFingerprints();
	const std::string prefix = StringFromFormat("%s_ch%d_", __AudioDiscID().c_str(), index + 1);
	for (const auto &entry : g_fingerprints) {
		// Excluding itself: if the dump file was deleted by hand, the
		// segment must be written again, not discarded as its own duplicate.
		if (entry.first != base && entry.first.rfind(prefix, 0) == 0 &&
			__AudioFingerprintSimilarity(fp, entry.second) > 0.95f) {
			INFO_LOG(Log::sceAudio, "Dump audio: %s is a duplicate of %s, discarded", base.c_str(), entry.first.c_str());
			seg.pcm.clear();
			return;
		}
	}
	if (!File::Exists(path)) {
		Path dir = GetSysDirectory(DIRECTORY_AUDIO);
		if (!File::Exists(dir)) File::CreateDir(dir);
		File::CreateEmptyFile(path);
		WaveFileWriter writer;
		if (writer.Start(path, hwSampleRate)) {
			writer.AddStereoSamples(seg.pcm.data(), (u32)frames);
			writer.Stop();
			INFO_LOG(Log::sceAudio, "Dump audio: %s (%d frames)", path.c_str(), (int)frames);
		} else {
			// Do not leave the empty file behind: it would block every
			// later dump of this segment and load as a broken replacement.
			File::Delete(path);
		}
	}
	// Register once, and only if the dump file actually exists. Registering
	// unconditionally appended a duplicate registry line every time the
	// same segment closed, and a failed write blocked future dumps.
	if (File::Exists(path) && g_fingerprints.find(base) == g_fingerprints.end()) {
		g_fingerprints[base] = fp;
		FILE *f = File::OpenCFile(__AudioFingerprintPath(), "ab");
		if (f) {
			fprintf(f, "%s", base.c_str());
			for (float v : fp) fprintf(f, " %.4f", v);
			fprintf(f, "\n");
			fclose(f);
		}
	}
	seg.pcm.clear();
}

// Feeds one mixed block of original (pre-replace) stereo samples.
static void __AudioFeedSegment(int index, const s16 *stereo, u32 frames) {
	if (!g_Config.bDumpAudio && !g_Config.bAudioReplace) return;
	if (g_Config.bAudioReplace && !g_lastAudioReplace) {
		g_replaceCache.clear();
	}
	g_lastAudioReplace = g_Config.bAudioReplace;
	AudioSegment &seg = g_segments[index];
	seg.fedThisBlock = true;
	int peak = 0;
	for (u32 i = 0; i < frames * 2; i++) {
		peak = std::max(peak, std::abs((int)stereo[i]));
	}
	if (!seg.active) {
		if (peak <= 64) return;
		u32 hash = 2166136261u;
		auto mixHash = [&hash](u8 b) { hash ^= b; hash *= 16777619u; };
		mixHash((u8)(index + 1));
		for (u32 i = 0; i < frames * 2; i++) {
			mixHash((u8)(stereo[i] & 0xFF));
			mixHash((u8)((stereo[i] >> 8) & 0xFF));
		}
		seg.active = true;
		seg.hash = hash;
		seg.silenceFrames = 0;
		seg.pcm.clear();
		seg.replaceCursor = 0;
		seg.replace.reset();
		if (g_Config.bAudioReplace) {
			const std::string base = __AudioSegmentBase(index, hash);
			auto it = g_replaceCache.find(base);
			if (it == g_replaceCache.end()) {
				Path dir = GetSysDirectory(DIRECTORY_AUDIO);
				auto loaded = __AudioLoadReplacePcm(dir / (base + ".pcm"));
				if (!loaded) loaded = __AudioLoadReplaceWav(dir / (base + ".wav"), hwSampleRate);
				it = g_replaceCache.emplace(base, loaded).first;
			}
			seg.replace = it->second;
		}
	}
	// Only keep the samples when dumping. In replace-only mode this
	// otherwise accumulates up to ten minutes of PCM per channel.
	if (g_Config.bDumpAudio) {
		seg.pcm.insert(seg.pcm.end(), stereo, stereo + frames * 2);
	}
	seg.silenceFrames = peak <= 64 ? seg.silenceFrames + (int)frames : 0;
	if (seg.silenceFrames > kAudioSilenceCloseFrames || seg.pcm.size() / 2 > (size_t)hwSampleRate * 600) {
		__AudioCloseSegment(index);
	}
}

// Called once per mixed block: channels that fed nothing are silent.
static void __AudioSegmentTick() {
	for (int i = 0; i < (int)ARRAY_SIZE(g_segments); i++) {
		AudioSegment &seg = g_segments[i];
		if (seg.active && !seg.fedThisBlock) {
			seg.silenceFrames += hwBlockSize;
			// Keep the pause in the dump (the close trims it if it is at the end),
			// and keep the replacement running so it stays in sync.
			if (g_Config.bDumpAudio) {
				seg.pcm.insert(seg.pcm.end(), (size_t)hwBlockSize * 2, (s16)0);
			}
			if (seg.replace) {
				seg.replaceCursor += hwBlockSize;
			}
			if (seg.silenceFrames > kAudioSilenceCloseFrames) {
				__AudioCloseSegment(i);
			}
		}
		seg.fedThisBlock = false;
	}
}

static bool __AudioReplaceSample(int index, int &l, int &r) {
	AudioSegment &seg = g_segments[index];
	if (!seg.active || !seg.replace) {
		return false;
	}
	if (seg.replaceCursor >= seg.replace->size() / 2) {
		// Replacement shorter than the segment: pad with silence to the
		// segment end instead of letting the original audio leak back in.
		l = 0;
		r = 0;
		return true;
	}
	l = (*seg.replace)[seg.replaceCursor * 2];
	r = (*seg.replace)[seg.replaceCursor * 2 + 1];
	seg.replaceCursor++;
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
	s16 orig[hwBlockSize * 2] = {};
	if (Memory::IsValidRange(chan.sampleAddress, count * stride)) {
		const s16_le *src = (const s16_le *)Memory::GetPointerUnchecked(chan.sampleAddress);
		for (u32 s = 0; s < count; s++) {
			if (played + s < chan.prefetch.count) {
				orig[s * 2] = chan.prefetch.samples[(played + s) * 2];
				orig[s * 2 + 1] = chan.prefetch.samples[(played + s) * 2 + 1];
			} else if (mono) {
				orig[s * 2] = orig[s * 2 + 1] = src[s];
			} else {
				orig[s * 2] = src[s * 2];
				orig[s * 2 + 1] = src[s * 2 + 1];
			}
		}
	}
	__AudioFeedSegment(chan.index, orig, count);
	if (!chan.mute) {
		for (u32 s = 0; s < count; s++) {
			int l = orig[s * 2], r = orig[s * 2 + 1];
			__AudioReplaceSample(chan.index, l, r);
			mixBuffer[s * 2] += ApplyChannelVolume(l, chan.leftVolume);
			mixBuffer[s * 2 + 1] += ApplyChannelVolume(r, chan.rightVolume);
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
	s16 orig[hwBlockSize * 2] = {};
	int outCount = 0;
	for (int out = 0; out < hwBlockSize; out++) {
		if (chan.bufferCount == 0) {
			break;
		}
		int l0 = 0, r0 = 0;
		if (__AudioSRCReadSample(chan, 0, chan.playedSamples, l0, r0)) {
			int l1 = l0;
			int r1 = r0;
			if (resampling) {
				if (chan.playedSamples + 1 < chan.buffers[0].samples) {
					__AudioSRCReadSample(chan, 0, chan.playedSamples + 1, l1, r1);
				} else if (chan.bufferCount > 1) {
					__AudioSRCReadSample(chan, 1, 0, l1, r1);
				}
			}
			const int frac = (int)(chan.frac >> 1);
			orig[out * 2] = (s16)std::clamp(l0 + (((l1 - l0) * frac) >> 15), -32768, 32767);
			orig[out * 2 + 1] = (s16)std::clamp(r0 + (((r1 - r0) * frac) >> 15), -32768, 32767);
		}
		outCount = out + 1;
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
				__AudioSRCPrefetch(chan);
				woke |= __AudioSRCCompleted(chan);
			}
		}
	}
	__AudioFeedSegment(PSP_AUDIO_CHANNEL_MAX, orig, outCount);
	if (!chan.mute) {
		for (int out = 0; out < outCount; out++) {
			int l = orig[out * 2], r = orig[out * 2 + 1];
			__AudioReplaceSample(PSP_AUDIO_CHANNEL_MAX, l, r);
			mixBuffer[out * 2] += ApplyChannelVolume(l, leftVol);
			mixBuffer[out * 2 + 1] += ApplyChannelVolume(r, rightVol);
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
	__AudioSegmentTick();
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
