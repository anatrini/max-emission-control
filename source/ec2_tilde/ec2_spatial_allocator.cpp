/**
 * ec2_spatial_allocator.cpp
 * Implementation of multichannel spatial allocation strategies
 */

#include "ec2_spatial_allocator.h"
#include <algorithm>
#include <limits>

namespace ec2 {

SpatialAllocator::SpatialAllocator() {
  mActiveCount.fill(0);
  mRng.seed(mParams.randSeed);
}

void SpatialAllocator::updateParameters(const SpatialParameters& params) {
  // Re-seed RNG if seed changed
  if (params.randSeed != mParams.randSeed) {
    mRng.seed(params.randSeed);
  }

  mParams = params;

  // Validate and clamp channel list
  for (int& ch : mParams.channelList) {
    ch = std::clamp(ch, 0, MAX_AUDIO_OUTS - 1);
  }
}

void SpatialAllocator::reset() {
  mLastChannel = 0;
  mActiveCount.fill(0);
  mTrajectoryPhase = mParams.trajOffset;
  mLastRandomChannel = 0.0f;
  mLastWeightedIndex = -1;
  mGrainCounter = 0;
}

PanningVector SpatialAllocator::allocate(const GrainMetadata& grain) {
  mGrainCounter++;

  PanningVector pv;  // Silent
  switch (mParams.mode) {
    case AllocationMode::FIXED:
      pv = allocateFixed(grain);
      break;
    case AllocationMode::ROUNDROBIN:
      pv = allocateRoundRobin(grain);
      break;
    case AllocationMode::RANDOM:
      pv = allocateRandom(grain);
      break;
    case AllocationMode::WEIGHTED:
      pv = allocateWeighted(grain);
      break;
    case AllocationMode::LOADBALANCE:
      pv = allocateLoadBalance(grain);
      break;
    case AllocationMode::PITCHMAP:
      pv = allocatePitchmap(grain);
      break;
    case AllocationMode::TRAJECTORY:
      pv = allocateTrajectory(grain);
      break;
    case AllocationMode::DISTANCE:
      pv = allocateDistance(grain);
      break;
  }

  // Count the grain on every channel it plays on; releaseGrain() undoes exactly this
  for (int ch = 0; ch < MAX_AUDIO_OUTS; ++ch) {
    if (pv.gains[ch] != 0.0f) mActiveCount[ch]++;
  }

  return pv;
}

void SpatialAllocator::releaseGrain(const std::array<float, MAX_AUDIO_OUTS>& gains) {
  for (int ch = 0; ch < MAX_AUDIO_OUTS; ++ch) {
    if (gains[ch] != 0.0f) mActiveCount[ch] = std::max(0, mActiveCount[ch] - 1);
  }
}

// ============================================================================
// MODE: Fixed
// ============================================================================

PanningVector SpatialAllocator::allocateFixed(const GrainMetadata& grain) {
  PanningVector pv;

  int ch = std::clamp(mParams.fixedChannel, 0, MAX_AUDIO_OUTS - 1);
  pv.gains[ch] = 1.0f;

  if (mParams.dualChannel) {
    int ch2 = std::clamp(mParams.fixedChannel2, 0, MAX_AUDIO_OUTS - 1);
    pv.gains[ch2] = 1.0f;
    pv.normalizeEnergy();
  }

  return pv;
}

// ============================================================================
// MODE: Round-robin
// ============================================================================

PanningVector SpatialAllocator::allocateRoundRobin(const GrainMetadata& grain) {
  PanningVector pv;

  if (mParams.channelList.empty()) {
    return pv;
  }

  // Get next channel in sequence
  int listSize = static_cast<int>(mParams.channelList.size());
  int nextIndex = (mLastChannel + mParams.roundRobinStep) % listSize;
  int ch = mParams.channelList[nextIndex];

  // Apply jitter if enabled
  std::uniform_real_distribution<float> dist01(0.0f, 1.0f);
  if (mParams.jitterProb > 0.0f && dist01(mRng) < mParams.jitterProb) {
    ch = applyJitter(ch);
  }

  // Assign to channel
  ch = std::clamp(ch, 0, MAX_AUDIO_OUTS - 1);
  pv.gains[ch] = 1.0f;

  // Update state
  mLastChannel = nextIndex;

  return pv;
}

// ============================================================================
// MODE: Random (uniform)
// ============================================================================

PanningVector SpatialAllocator::allocateRandom(const GrainMetadata& grain) {
  PanningVector pv;

  if (mParams.channelList.empty()) {
    return pv;
  }

  // Apply spatial correlation
  float targetChannel;
  std::uniform_real_distribution<float> dist01(0.0f, 1.0f);

  if (mParams.spatialCorr > 0.0f && mGrainCounter > 1) {
    // Blend between last channel and new random choice
    float randomChannel = dist01(mRng) * mParams.channelList.size();
    targetChannel = mParams.spatialCorr * mLastRandomChannel +
                   (1.0f - mParams.spatialCorr) * randomChannel;
  } else {
    // Pure random
    targetChannel = dist01(mRng) * mParams.channelList.size();
  }

  mLastRandomChannel = targetChannel;

  // Convert to channel indices
  if (mParams.spread > 0.0f) {
    // Pan between adjacent channels
    int idx = static_cast<int>(std::floor(targetChannel));
    idx = std::clamp(idx, 0, static_cast<int>(mParams.channelList.size()) - 1);

    int chL = mParams.channelList[idx];
    int chR = mParams.channelList[(idx + 1) % mParams.channelList.size()];

    float alpha = targetChannel - std::floor(targetChannel);
    alpha *= mParams.spread;  // Scale by spread amount

    panBetweenChannels(pv, chL, chR, alpha);
  } else {
    // Hard assignment (floor: targetChannel is in [0, size), round would halve
    // the first channel's probability and give 1.5x to the last one)
    int idx = static_cast<int>(std::floor(targetChannel));
    idx = std::clamp(idx, 0, static_cast<int>(mParams.channelList.size()) - 1);
    int ch = mParams.channelList[idx];

    pv.gains[ch] = 1.0f;
  }

  return pv;
}

// ============================================================================
// MODE: Weighted random
// ============================================================================

PanningVector SpatialAllocator::allocateWeighted(const GrainMetadata& grain) {
  PanningVector pv;

  if (mParams.channelList.empty()) {
    return pv;
  }

  // Create cumulative distribution from weights
  std::vector<float> cumulativeWeights;
  cumulativeWeights.reserve(mParams.channelList.size());

  float cumSum = 0.0f;
  for (int ch : mParams.channelList) {
    cumSum += mParams.weights[ch];
    cumulativeWeights.push_back(cumSum);
  }

  // Normalize
  if (cumSum > 0.0f) {
    for (float& w : cumulativeWeights) {
      w /= cumSum;
    }
  }

  // Sample from distribution
  std::uniform_real_distribution<float> dist01(0.0f, 1.0f);
  float u = dist01(mRng);

  // Find channel
  int selectedIdx = 0;
  for (size_t i = 0; i < cumulativeWeights.size(); ++i) {
    if (u <= cumulativeWeights[i]) {
      selectedIdx = static_cast<int>(i);
      break;
    }
  }

  // Spatial correlation: with probability spatialCorr stay on the previous channel.
  // Repeating a weighted draw keeps the long-term channel proportions equal to the weights.
  if (mParams.spatialCorr > 0.0f && mLastWeightedIndex >= 0 &&
      mLastWeightedIndex < static_cast<int>(mParams.channelList.size()) &&
      mParams.weights[mParams.channelList[mLastWeightedIndex]] > 0.0f &&
      dist01(mRng) < mParams.spatialCorr) {
    selectedIdx = mLastWeightedIndex;
  }
  mLastWeightedIndex = selectedIdx;

  int ch = mParams.channelList[selectedIdx];

  // Apply spread if enabled
  if (mParams.spread > 0.0f && selectedIdx + 1 < static_cast<int>(mParams.channelList.size())) {
    int chR = mParams.channelList[selectedIdx + 1];
    float alpha = mParams.spread * 0.5f;  // Gentle spread
    panBetweenChannels(pv, ch, chR, alpha);
  } else {
    pv.gains[ch] = 1.0f;
  }

  return pv;
}

// ============================================================================
// MODE: Load-balance
// ============================================================================

PanningVector SpatialAllocator::allocateLoadBalance(const GrainMetadata& grain) {
  PanningVector pv;

  if (mParams.channelList.empty()) {
    return pv;
  }

  // Find minimum active count among allowed channels
  int minCount = std::numeric_limits<int>::max();
  std::vector<int> candidates;

  for (int ch : mParams.channelList) {
    // Skip if over max active threshold
    if (mParams.maxActivePerChannel > 0 &&
        mActiveCount[ch] >= mParams.maxActivePerChannel) {
      continue;
    }

    if (mActiveCount[ch] < minCount) {
      minCount = mActiveCount[ch];
      candidates.clear();
      candidates.push_back(ch);
    } else if (mActiveCount[ch] == minCount) {
      candidates.push_back(ch);
    }
  }

  if (candidates.empty()) {
    // All channels at max - fall back to first available
    candidates.push_back(mParams.channelList[0]);
  }

  // Resolve tie
  int ch;
  if (candidates.size() == 1) {
    ch = candidates[0];
  } else {
    if (mParams.tieBreak == TieBreakMode::RANDOM) {
      std::uniform_int_distribution<int> dist(0, static_cast<int>(candidates.size()) - 1);
      ch = candidates[dist(mRng)];
    } else {  // ROUNDROBIN
      // Use last channel to pick next in round-robin fashion
      auto it = std::find(candidates.begin(), candidates.end(), mLastChannel);
      if (it != candidates.end()) {
        ch = candidates[(std::distance(candidates.begin(), it) + 1) % candidates.size()];
      } else {
        ch = candidates[0];
      }
    }
  }

  pv.gains[ch] = 1.0f;
  mLastChannel = ch;

  return pv;
}

// ============================================================================
// MODE: Pitchmap
// ============================================================================

PanningVector SpatialAllocator::allocatePitchmap(const GrainMetadata& grain) {
  PanningVector pv;

  if (mParams.channelList.empty()) {
    return pv;
  }

  // Normalize pitch to [0, 1]
  float pitch = grain.pitch;
  float u;

  // pitchMin == pitchMax would divide by zero (NaN → invalid channel index):
  // map to the middle of the array, as allocateDistance does.
  // pitchMin > pitchMax stays valid (inverted mapping).
  if (mParams.pitchLogCurve) {
    // Logarithmic mapping
    float logPitch = std::log2(std::max(pitch, 1.0f));
    float logMin = std::log2(mParams.pitchMin);
    float logMax = std::log2(mParams.pitchMax);
    u = (logMax != logMin) ? (logPitch - logMin) / (logMax - logMin) : 0.5f;
  } else {
    // Linear mapping
    u = (mParams.pitchMax != mParams.pitchMin)
        ? (pitch - mParams.pitchMin) / (mParams.pitchMax - mParams.pitchMin) : 0.5f;
  }

  u = std::clamp(u, 0.0f, 1.0f);

  // Map to continuous channel index
  float idx = u * (mParams.channelList.size() - 1);

  // Apply jitter
  if (mParams.pitchJitter > 0.0f) {
    std::normal_distribution<float> dist(0.0f, mParams.pitchJitter);
    idx += dist(mRng);
    idx = std::clamp(idx, 0.0f, static_cast<float>(mParams.channelList.size() - 1));
  }

  // Get channels and pan
  int chL_idx = static_cast<int>(std::floor(idx));
  int chR_idx = std::min(chL_idx + 1, static_cast<int>(mParams.channelList.size()) - 1);

  int chL = mParams.channelList[chL_idx];
  int chR = mParams.channelList[chR_idx];

  float alpha = idx - std::floor(idx);

  panBetweenChannels(pv, chL, chR, alpha);

  return pv;
}

// ============================================================================
// MODE: Trajectory
// ============================================================================

PanningVector SpatialAllocator::allocateTrajectory(const GrainMetadata& grain) {
  PanningVector pv;

  if (mParams.channelList.empty()) {
    return pv;
  }

  // Evaluate trajectory at grain emission time
  float pos = evaluateTrajectory(grain.emissionTime);

  // Apply depth (proportion of array covered)
  float centerOffset = (1.0f - mParams.trajDepth) * 0.5f;
  pos = centerOffset + pos * mParams.trajDepth;

  // Map to continuous channel index
  float idx = pos * (mParams.channelList.size() - 1);

  // Get channels and pan
  int chL_idx = static_cast<int>(std::floor(idx));
  int chR_idx = (chL_idx + 1) % mParams.channelList.size();  // Wrap around

  int chL = mParams.channelList[chL_idx];
  int chR = mParams.channelList[chR_idx];

  float alpha = idx - std::floor(idx);

  panBetweenChannels(pv, chL, chR, alpha);

  return pv;
}

// ============================================================================
// MODE: Distance (3D position-based)
// ============================================================================

PanningVector SpatialAllocator::allocateDistance(const GrainMetadata& grain) {
  PanningVector pv;

  if (mParams.channelList.empty()) return pv;

  // Derive a virtual "distance" from the grain's spectral centroid using a
  // log-frequency mapping: high spectral content is perceived as near,
  // low spectral content as far.  Uses distFreqMin/distFreqMax to define the
  // frequency range that spans the nearClip–farClip distance interval.
  float centroid = std::max(grain.spectralCentroid, 1.0f);
  float logCentroid = std::log2(centroid);
  float logMin = std::log2(std::max(mParams.distFreqMin, 1.0f));
  float logMax = std::log2(std::max(mParams.distFreqMax, mParams.distFreqMin + 1.0f));
  float centroidNorm = (logMax > logMin)
      ? std::clamp((logCentroid - logMin) / (logMax - logMin), 0.0f, 1.0f)
      : 0.5f;

  // High centroid → near (distance = nearClip), low centroid → far (= farClip).
  // Exponential interpolation: the level falls by a constant number of dB per octave
  // (40 dB over the whole range with the default near/far/attenuation).
  float distance = mParams.nearClip *
                   std::pow(mParams.farClip / mParams.nearClip, 1.0f - centroidNorm);

  // Inverse power-law attenuation: gain = (nearClip / distance)^attenuation
  float gain = 1.0f;
  if (distance > 0.0f && mParams.nearClip > 0.0f) {
    gain = std::pow(mParams.nearClip / distance, mParams.distanceAttenuation);
    gain = std::clamp(gain, 0.0f, 1.0f);
  }

  // Channel assignment: round-robin through allowed channels
  int listSize = static_cast<int>(mParams.channelList.size());
  int idx = std::abs(grain.grainIndex) % listSize;
  int ch = std::clamp(mParams.channelList[idx], 0, MAX_AUDIO_OUTS - 1);

  pv.gains[ch] = gain;

  return pv;
}

// ============================================================================
// Helper functions
// ============================================================================

void SpatialAllocator::panBetweenChannels(PanningVector& pv, int chL, int chR, float alpha) {
  // Same channel on both sides (e.g. pitch-map at the end of its range): full gain.
  // Without this, the second assignment overwrote the first with sin(0) = 0 (silence)
  if (chL == chR) {
    pv.gains[chL] = 1.0f;
    return;
  }

  // Constant-power panning
  alpha = std::clamp(alpha, 0.0f, 1.0f);

  float angleR = alpha * M_PI * 0.5f;

  pv.gains[chL] = std::cos(angleR);
  pv.gains[chR] = std::sin(angleR);
}

float SpatialAllocator::getContinuousChannelIndex(float normalizedPos) {
  if (mParams.channelList.empty()) {
    return 0.0f;
  }
  return normalizedPos * (mParams.channelList.size() - 1);
}

int SpatialAllocator::applyJitter(int baseChannel) {
  if (mParams.jitterAmount <= 0.0f) {
    return baseChannel;
  }

  std::normal_distribution<float> dist(0.0f, mParams.jitterAmount);
  float jitter = dist(mRng);
  int newChannel = baseChannel + static_cast<int>(std::round(jitter));

  // Keep within allowed channels
  if (!mParams.channelList.empty()) {
    newChannel = std::clamp(newChannel, 0, static_cast<int>(mParams.channelList.size()) - 1);
    return mParams.channelList[newChannel];
  }

  return std::clamp(newChannel, 0, MAX_AUDIO_OUTS - 1);
}

bool SpatialAllocator::isChannelAllowed(int ch) const {
  if (mParams.channelList.empty()) {
    return ch >= 0 && ch < mParams.numChannels;
  }
  return std::find(mParams.channelList.begin(), mParams.channelList.end(), ch) !=
         mParams.channelList.end();
}

float SpatialAllocator::evaluateTrajectory(double time) {
  // Compute phase based on rate and time (in double: time grows without bound)
  float phase = static_cast<float>(
      std::fmod(mParams.trajOffset + mParams.trajRate * time, 1.0));  // Wrap to [0, 1]

  float pos = 0.0f;

  switch (mParams.trajShape) {
    case TrajectoryShape::SINE:
      pos = 0.5f + 0.5f * std::sin(phase * 2.0f * M_PI);
      break;

    case TrajectoryShape::SAW:
      pos = phase;
      break;

    case TrajectoryShape::TRIANGLE:
      pos = (phase < 0.5f) ? (2.0f * phase) : (2.0f * (1.0f - phase));
      break;

    case TrajectoryShape::RANDOMWALK: {
      // Simple random walk - advance trajectory phase with random steps
      std::uniform_real_distribution<float> dist(-0.1f, 0.1f);
      mTrajectoryPhase += dist(mRng);
      mTrajectoryPhase = std::clamp(mTrajectoryPhase, 0.0f, 1.0f);
      pos = mTrajectoryPhase;
      break;
    }

    case TrajectoryShape::SPIRAL: {
      // Spiral trajectory: circular motion with expanding/contracting radius
      // spiral_factor controls tightness (0=pure circle, 1=tight spiral)
      float angle = phase * 2.0f * M_PI;
      float radius = 0.5f + 0.5f * mParams.spiralFactor * std::sin(phase * 2.0f * M_PI);
      pos = 0.5f + radius * std::sin(angle);
      break;
    }

    case TrajectoryShape::PENDULUM: {
      // Damped pendulum oscillation: exponentially decaying sinusoidal motion
      // pendulum_decay controls damping (0=no damping, 1=heavy damping)
      float decay = std::exp(-mParams.pendulumDecay * 10.0f * phase);
      pos = 0.5f + 0.5f * decay * std::sin(phase * 2.0f * M_PI);
      break;
    }

    case TrajectoryShape::CUSTOM:
      // TODO: Allow user-defined trajectory function
      pos = phase;
      break;
  }

  return std::clamp(pos, 0.0f, 1.0f);
}

}  // namespace ec2
