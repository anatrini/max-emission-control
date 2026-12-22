/**
 * ec2_grain.cpp
 * Implementation of grain voice for granular synthesis
 * Adapted from EmissionControl2 for Max/MSP
 */

#include "ec2_grain.h"
#include <algorithm>
#include <atomic>
#include <cmath>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace ec2 {

Grain::Grain() { mEnvelope.reset(); }

void Grain::configure(const GrainParameters &params, float sampleRate) {
  mSource = params.sourceBuffer;
  mActiveVoiceCount = params.activeVoiceCount;

  // Update sample rate if changed
  if (static_cast<int>(sampleRate) != mPrevSampleRate) {
    mPrevSampleRate = static_cast<int>(sampleRate);
    mSampleRate = sampleRate;
  }

  // Reset filter delay lines to prevent DC contamination from the previous grain.
  // zeroState() preserves coefficients so configureFilter() can skip expensive
  // recomputation (pow/sin/cos) when freq/resonance haven't changed.
  mBpf1L.zeroState(); mBpf2L.zeroState(); mBpf3L.zeroState();
  mBpf1R.zeroState(); mBpf2R.zeroState(); mBpf3R.zeroState();

  // Set duration
  mDurationS = params.durationMs / 1000.0f;
  if (mDurationS <= 0.0f)
    mDurationS = 0.001f;

  // Configure envelope
  mEnvelope.setSamplingRate(sampleRate);
  mEnvelope.set(mDurationS, params.envelope);
  mEnvelope.reset();

  // Configure playback
  configurePlayback(params.currentIndex, params.transposition);

  // Configure amplitude (with voice count compensation)
  int voiceCount = (mActiveVoiceCount != nullptr) ? mActiveVoiceCount->load(std::memory_order_relaxed) : 1;

  configureAmplitude(params.amplitudeDb, voiceCount);

  // Configure panning (stereo or multichannel)
  // Keep the allocator's gains in both cases: they are needed to release the grain
  mChannelGains = params.channelGains;
  if (params.useMultichannelGains) {
    // Use multichannel gains from spatial allocator
    mUseMultichannelGains = true;
    // Apply amplitude to all gains
    for (float &gain : mChannelGains) {
      gain *= mAmp;
    }
  } else {
    // Use legacy stereo panning
    mUseMultichannelGains = false;
    configurePan(params.pan, mAmp);
  }

  // Configure filter
  int sourceChannels = (mSource != nullptr) ? mSource->channels : 1;
  configureFilter(params.filterFreq, params.resonance, sourceChannels);
}

bool Grain::process(float &outLeft, float &outRight) {
  // Check if envelope is done
  if (mEnvelope.isDone()) {
    if (mActiveVoiceCount != nullptr) {
      mActiveVoiceCount->fetch_sub(1, std::memory_order_relaxed);
    }
    outLeft = 0.0f;
    outRight = 0.0f;
    return false; // Grain finished
  }

  // Safety check - terminate grain if no valid source
  if (mSource == nullptr || mSource->size == 0) {
    if (mActiveVoiceCount != nullptr) {
      mActiveVoiceCount->fetch_sub(1, std::memory_order_relaxed);
    }
    outLeft = 0.0f;
    outRight = 0.0f;
    return false;
  }

  // Dispatch to optimized template
  if (mSource->channels == 1) {
    if (mBypassFilter) {
      return processTemplate<1, false>(outLeft, outRight);
    } else {
      return processTemplate<1, true>(outLeft, outRight);
    }
  } else {
    if (mBypassFilter) {
      return processTemplate<2, false>(outLeft, outRight);
    } else {
      return processTemplate<2, true>(outLeft, outRight);
    }
  }
}

template <int SourceChannels, bool FilterActive>
bool Grain::processTemplate(float &outLeft, float &outRight) {
  // Get envelope value
  float envVal = mEnvelope();

  // Get playback index
  float sourceIndex = mPlaybackIndex();
  int iSourceIndex = static_cast<int>(sourceIndex);

  // Wrap index if out of bounds
  // Note: This wrapping logic could also be optimized but we'll keep it for
  // safety
  if (iSourceIndex >= static_cast<int>(mSource->frames) - mSource->channels ||
      iSourceIndex < 0) {
    sourceIndex = std::fmod(
        sourceIndex, static_cast<float>(mSource->frames - mSource->channels));
    iSourceIndex = static_cast<int>(sourceIndex);
    if (iSourceIndex < 0) {
      sourceIndex += (mSource->frames - mSource->channels);
      iSourceIndex += (mSource->frames - mSource->channels);
    }
  }

  mSourceIndex = sourceIndex;

  float currentSampleL = 0.0f;
  float currentSampleR = 0.0f;

  if constexpr (SourceChannels == 1) {
    // Mono source - linear interpolation
    mBefore = mSource->data[iSourceIndex];
    mAfter = mSource->data[iSourceIndex + 1];
    mDecimal = sourceIndex - iSourceIndex;
    currentSampleL = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

    // Apply filter
    if constexpr (FilterActive) {
      currentSampleL = filterSample(currentSampleL, mCascadeFilterMix, false);
    }

    // Apply envelope and pan
    outLeft = currentSampleL * envVal * mLeftGain;
    outRight = currentSampleL * envVal * mRightGain;

  } else { // SourceChannels == 2
    // Stereo source - process left channel
    mBefore = mSource->data[iSourceIndex * 2];
    mAfter = mSource->data[iSourceIndex * 2 + 2];
    mDecimal = sourceIndex - iSourceIndex;
    currentSampleL = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

    if constexpr (FilterActive) {
      currentSampleL = filterSample(currentSampleL, mCascadeFilterMix, false);
    }

    outLeft = currentSampleL * envVal * mLeftGain;

    // Process right channel
    mBefore = mSource->get(iSourceIndex * 2 + 1);
    mAfter = mSource->get(iSourceIndex * 2 + 3);
    mDecimal = (sourceIndex + 1.0f) - (iSourceIndex + 1);
    currentSampleR = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

    if constexpr (FilterActive) {
      currentSampleR = filterSample(currentSampleR, mCascadeFilterMix, true);
    }

    outRight = currentSampleR * envVal * mRightGain;
  }

  return true; // Grain still active
}

bool Grain::processMultichannel(float **outputs, int numChannels) {
  // Check if envelope is done
  if (mEnvelope.isDone()) {
    if (mActiveVoiceCount != nullptr) {
      mActiveVoiceCount->fetch_sub(1, std::memory_order_relaxed);
    }
    return false; // Grain finished
  }

  // Safety check - terminate grain if no valid source
  if (mSource == nullptr || mSource->size == 0) {
    if (mActiveVoiceCount != nullptr) {
      mActiveVoiceCount->fetch_sub(1, std::memory_order_relaxed);
    }
    return false;
  }

  // Dispatch to optimized template (envelope and playback handled inside)
  if (mSource->channels == 1) {
    if (mBypassFilter) {
      return processMultichannelTemplate<1, false>(outputs, numChannels);
    } else {
      return processMultichannelTemplate<1, true>(outputs, numChannels);
    }
  } else {
    if (mBypassFilter) {
      return processMultichannelTemplate<2, false>(outputs, numChannels);
    } else {
      return processMultichannelTemplate<2, true>(outputs, numChannels);
    }
  }
}

template <int SourceChannels, bool FilterActive>
bool Grain::processMultichannelTemplate(float **outputs, int numChannels) {
  // Get envelope value
  float envVal = mEnvelope();

  // Get playback index
  float sourceIndex = mPlaybackIndex();
  int iSourceIndex = static_cast<int>(sourceIndex);

  // Wrap index if out of bounds
  if (iSourceIndex >= static_cast<int>(mSource->frames) - mSource->channels ||
      iSourceIndex < 0) {
    sourceIndex = std::fmod(
        sourceIndex, static_cast<float>(mSource->frames - mSource->channels));
    iSourceIndex = static_cast<int>(sourceIndex);
    if (iSourceIndex < 0) {
      sourceIndex += (mSource->frames - mSource->channels);
      iSourceIndex += (mSource->frames - mSource->channels);
    }
  }

  mSourceIndex = sourceIndex;

  float currentSampleL = 0.0f;
  float currentSampleR = 0.0f;

  if constexpr (SourceChannels == 1) {
    // Mono source - linear interpolation
    mBefore = mSource->data[iSourceIndex];
    mAfter = mSource->data[iSourceIndex + 1];
    mDecimal = sourceIndex - iSourceIndex;
    currentSampleL = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

    // Apply filter
    if constexpr (FilterActive) {
      currentSampleL = filterSample(currentSampleL, mCascadeFilterMix, false);
    }

    // Apply envelope
    currentSampleL *= envVal;

    // Distribute to channels
    if (mUseMultichannelGains) {
      // Use multichannel gains from spatial allocator
      int maxCh = std::min(numChannels, MAX_AUDIO_OUTS);
      for (int ch = 0; ch < maxCh; ++ch) {
        outputs[ch][0] += currentSampleL * mChannelGains[ch];
      }
    } else {
      // Use legacy stereo panning
      if (numChannels >= 1) outputs[0][0] += currentSampleL * mLeftGain;
      if (numChannels >= 2) outputs[1][0] += currentSampleL * mRightGain;
    }

  } else { // SourceChannels == 2
    // Stereo source - process left channel
    mBefore = mSource->data[iSourceIndex * 2];
    mAfter = mSource->data[iSourceIndex * 2 + 2];
    mDecimal = sourceIndex - iSourceIndex;
    currentSampleL = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

    if constexpr (FilterActive) {
      currentSampleL = filterSample(currentSampleL, mCascadeFilterMix, false);
    }

    currentSampleL *= envVal;

    // Process right channel
    mBefore = mSource->get(iSourceIndex * 2 + 1);
    mAfter = mSource->get(iSourceIndex * 2 + 3);
    mDecimal = (sourceIndex + 1.0f) - (iSourceIndex + 1);
    currentSampleR = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

    if constexpr (FilterActive) {
      currentSampleR = filterSample(currentSampleR, mCascadeFilterMix, true);
    }

    currentSampleR *= envVal;

    // For stereo source, mix L+R and distribute to channels
    float monoMix = (currentSampleL + currentSampleR) * 0.5f;

    if (mUseMultichannelGains) {
      // Use multichannel gains from spatial allocator
      int maxCh = std::min(numChannels, MAX_AUDIO_OUTS);
      for (int ch = 0; ch < maxCh; ++ch) {
        outputs[ch][0] += monoMix * mChannelGains[ch];
      }
    } else {
      // Use legacy stereo panning
      if (numChannels >= 1) outputs[0][0] += monoMix * mLeftGain;
      if (numChannels >= 2) outputs[1][0] += monoMix * mRightGain;
    }
  }

  return true; // Grain still active
}

bool Grain::processBuffer(float** outBuffers, int numChannels, int numFrames) {
  // Safety check — terminate if no valid source
  if (mSource == nullptr || mSource->size == 0) {
    if (mActiveVoiceCount != nullptr) {
      mActiveVoiceCount->fetch_sub(1, std::memory_order_relaxed);
    }
    return false;
  }

  if (mSource->channels == 1) {
    if (mBypassFilter) {
      return processBufferTemplate<1, false>(outBuffers, numChannels, numFrames);
    } else {
      return processBufferTemplate<1, true>(outBuffers, numChannels, numFrames);
    }
  } else {
    if (mBypassFilter) {
      return processBufferTemplate<2, false>(outBuffers, numChannels, numFrames);
    } else {
      return processBufferTemplate<2, true>(outBuffers, numChannels, numFrames);
    }
  }
}

template <int SourceChannels, bool FilterActive>
bool Grain::processBufferTemplate(float** outBuffers, int numChannels, int numFrames) {
  for (int frame = 0; frame < numFrames; ++frame) {
    // Check envelope before generating sample
    if (mEnvelope.isDone()) {
      if (mActiveVoiceCount != nullptr) {
        mActiveVoiceCount->fetch_sub(1, std::memory_order_relaxed);
      }
      return false;  // Grain finished mid-buffer; caller leaves remaining frames at 0
    }

    float envVal = mEnvelope();

    // Get playback index and wrap to buffer bounds
    float sourceIndex = mPlaybackIndex();
    int iSourceIndex = static_cast<int>(sourceIndex);

    if (iSourceIndex >= static_cast<int>(mSource->frames) - mSource->channels ||
        iSourceIndex < 0) {
      sourceIndex = std::fmod(
          sourceIndex, static_cast<float>(mSource->frames - mSource->channels));
      iSourceIndex = static_cast<int>(sourceIndex);
      if (iSourceIndex < 0) {
        sourceIndex += (mSource->frames - mSource->channels);
        iSourceIndex += (mSource->frames - mSource->channels);
      }
    }

    mSourceIndex = sourceIndex;

    float currentSampleL = 0.0f;
    float currentSampleR = 0.0f;

    if constexpr (SourceChannels == 1) {
      mBefore = mSource->data[iSourceIndex];
      mAfter  = mSource->data[iSourceIndex + 1];
      mDecimal = sourceIndex - iSourceIndex;
      currentSampleL = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

      if constexpr (FilterActive) {
        currentSampleL = filterSample(currentSampleL, mCascadeFilterMix, false);
      }

      currentSampleL *= envVal;

      if (mUseMultichannelGains) {
        int maxCh = std::min(numChannels, MAX_AUDIO_OUTS);
        for (int ch = 0; ch < maxCh; ++ch) {
          outBuffers[ch][frame] += currentSampleL * mChannelGains[ch];
        }
      } else {
        if (numChannels >= 1) outBuffers[0][frame] += currentSampleL * mLeftGain;
        if (numChannels >= 2) outBuffers[1][frame] += currentSampleL * mRightGain;
      }

    } else {  // SourceChannels == 2
      mBefore = mSource->data[iSourceIndex * 2];
      mAfter  = mSource->data[iSourceIndex * 2 + 2];
      mDecimal = sourceIndex - iSourceIndex;
      currentSampleL = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

      if constexpr (FilterActive) {
        currentSampleL = filterSample(currentSampleL, mCascadeFilterMix, false);
      }

      mBefore = mSource->get(iSourceIndex * 2 + 1);
      mAfter  = mSource->get(iSourceIndex * 2 + 3);
      mDecimal = (sourceIndex + 1.0f) - (iSourceIndex + 1);
      currentSampleR = mBefore * (1.0f - mDecimal) + mAfter * mDecimal;

      if constexpr (FilterActive) {
        currentSampleR = filterSample(currentSampleR, mCascadeFilterMix, true);
      }

      float monoMix = (currentSampleL + currentSampleR) * 0.5f * envVal;

      if (mUseMultichannelGains) {
        int maxCh = std::min(numChannels, MAX_AUDIO_OUTS);
        for (int ch = 0; ch < maxCh; ++ch) {
          outBuffers[ch][frame] += monoMix * mChannelGains[ch];
        }
      } else {
        if (numChannels >= 1) outBuffers[0][frame] += currentSampleL * envVal * mLeftGain;
        if (numChannels >= 2) outBuffers[1][frame] += currentSampleR * envVal * mRightGain;
      }
    }
  }

  return true;
}

void Grain::reset() {
  mEnvelope.reset();
  mSource = nullptr;
  mSourceIndex = 0.0f;
  mUseMultichannelGains = false;
  mChannelGains.fill(0.0f);
  // Invalidate filter cache so the next grain reconfigures from scratch
  mLastFilterFreq = -1.0f;
  mLastFilterResonance = -1.0f;
  mLastSourceChannels = -1;
}

//=============================================================================
// Configuration Helpers
//=============================================================================

void Grain::configurePlayback(float startIndex, float transposition) {
  mPlaybackIndex.setSamplingRate(mSampleRate);
  float startSample = startIndex;
  float endSample = startSample + (mDurationS * mSampleRate * transposition);
  mPlaybackIndex.set(startSample, endSample, mDurationS);
}

void Grain::configureAmplitude(float dbIn, int voiceCount) {
  // Convert dB to linear amplitude
  mAmp = std::pow(10.0f, dbIn / 20.0f);

  // Voice count compensation (1/e law)
  // This prevents volume increase with grain overlap
  mAmp *= std::pow(static_cast<float>(voiceCount + 1), -0.367877f);
}

void Grain::configurePan(float pan, float amp) {
  // Constant power panning
  // pan: -1 (left) to +1 (right)
  // Using trigonometric pan law for constant power

  float panRad = pan * M_PI / 4.0f; // Map to -π/4 to +π/4
  float cosVal = std::cos(panRad);
  float sinVal = std::sin(panRad);

  mLeftGain = PAN_CONST * (cosVal - sinVal) * amp;
  mRightGain = PAN_CONST * (cosVal + sinVal) * amp;
}

void Grain::configureFilter(float freq, float resonance, int sourceChannels) {
  // Bypass filter if resonance is near zero
  if (resonance >= 0.0f && resonance < 0.00001f) {
    mBypassFilter = true;
    mLastFilterFreq = -1.0f;  // Invalidate cache on bypass transition
    return;
  }

  mBypassFilter = false;

  // Cache hit: coefficients are still valid (zeroState() only cleared delay lines).
  // Skip the expensive pow/sin/cos recomputation if params are unchanged.
  if (freq == mLastFilterFreq && resonance == mLastFilterResonance &&
      sourceChannels == mLastSourceChannels) {
    return;
  }
  mLastFilterFreq = freq;
  mLastFilterResonance = resonance;
  mLastSourceChannels = sourceChannels;

  // Process resonance with exponential curve
  // EC2's custom resonance curve: 13^(2.9 * (resonance - 0.5))
  float resProcess = std::pow(13.0f, 2.9f * (resonance - 0.5f));

  // Derive normalizer from the same formula (avoids magic number)
  static const float kMaxResProcess = std::pow(13.0f, 2.9f * 0.5f);  // = 41.2304
  mCascadeFilterMix = resProcess / kMaxResProcess;

  // EC2 original uses:
  // bpf_1.res(res_process) - where Gamma res() sets Q directly
  // bpf_2.res(log(res_process + 1))
  // bpf_3.res(res_process)

  // For filters 1 & 3: Q = res_process (range ~0.024 to ~41.2)
  // For filter 2: Q = log(res_process + 1) (range ~0.024 to ~3.74)
  float res2Q = std::log(resProcess + 1.0f);

  // Configure left channel filters
  mBpf1L.setBandpassQ(freq, mSampleRate, resProcess);  // Filter 1: Q = res_process
  mBpf2L.setBandpassQ(freq, mSampleRate, res2Q);       // Filter 2: Q = log(res_process+1)
  mBpf3L.setBandpassQ(freq, mSampleRate, resProcess);  // Filter 3: Q = res_process

  // Configure right channel filters (if stereo)
  if (sourceChannels == 2) {
    mBpf1R.setBandpassQ(freq, mSampleRate, resProcess);
    mBpf2R.setBandpassQ(freq, mSampleRate, res2Q);
    mBpf3R.setBandpassQ(freq, mSampleRate, resProcess);
  }
}

void Grain::initFilters(float sampleRate) {
  // Zero out all filter states
  mBpf1L.zero();
  mBpf2L.zero();
  mBpf3L.zero();
  mBpf1R.zero();
  mBpf2R.zero();
  mBpf3R.zero();

  // Set default filter parameters
  mBpf1L.setBandpass(440.0f, sampleRate);
  mBpf2L.setBandpass(440.0f, sampleRate);
  mBpf3L.setBandpass(440.0f, sampleRate);
  mBpf1R.setBandpass(440.0f, sampleRate);
  mBpf2R.setBandpass(440.0f, sampleRate);
  mBpf3R.setBandpass(440.0f, sampleRate);
}

float Grain::filterSample(float sample, float cascadeMix, bool isRightChannel) {
  float solo, cascade;

  if (!isRightChannel) {
    // Left channel: 3-stage cascade
    solo = mBpf1L(sample);
    cascade = mBpf3L(mBpf2L(solo));
  } else {
    // Right channel: 3-stage cascade
    solo = mBpf1R(sample);
    cascade = mBpf3R(mBpf2R(solo));
  }

  // Mix between single-stage and cascaded output
  return solo * (1.0f - cascadeMix) + cascade * cascadeMix;
}

} // namespace ec2
