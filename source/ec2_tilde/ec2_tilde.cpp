/// @file ec2_tilde.cpp
/// @brief EmissionControl2 granular synthesis external - Pure Max SDK
/// @author Alessandro Anatrini
/// @license GPL-3.0

#include "ext.h"
#include "ext_obex.h"
#include "z_dsp.h"
#include "ext_buffer.h"
#include <vector>
#include <memory>
#include <cstring>
#include <string>
#include <algorithm>
#include <arpa/inet.h>  // for htonl (network byte order)
#ifdef __SSE3__
#include <pmmintrin.h>
#endif

// EC2 engine includes
#include "ec2_constants.h"
#include "ec2_engine.h"
#include "ec2_utility.h"
#include "ec2_version.h"
#include "ec2_param_window.h"

// Buffer loading helper
namespace ec2_buffer_helper {
inline std::shared_ptr<ec2::AudioBuffer<float>>
loadFromMaxBuffer(const std::string& buffer_name) {
  if (buffer_name.empty()) return nullptr;

  auto buf_ref = buffer_ref_new(nullptr, gensym(buffer_name.c_str()));
  if (!buf_ref) return nullptr;

  auto buffer = buffer_ref_getobject(buf_ref);
  if (!buffer) {
    object_free(buf_ref);
    return nullptr;
  }

  long frames = buffer_getframecount(buffer);
  long channels = buffer_getchannelcount(buffer);

  if (frames == 0 || channels == 0) {
    object_free(buf_ref);
    return nullptr;
  }

  float* buffer_data = buffer_locksamples(buffer);
  if (!buffer_data) {
    object_free(buf_ref);
    return nullptr;
  }

  auto audio_buf = std::make_shared<ec2::AudioBuffer<float>>();
  audio_buf->channels = static_cast<int>(channels);
  audio_buf->frames = static_cast<int>(frames);
  audio_buf->size = static_cast<int>(frames * channels);
  audio_buf->data = new float[audio_buf->size];

  std::copy(buffer_data, buffer_data + audio_buf->size, audio_buf->data);

  buffer_unlocksamples(buffer);
  object_free(buf_ref);

  return audio_buf;
}
} // namespace ec2_buffer_helper

// LFO destination structure
// Note: No limit on destinations per LFO (matches original EC2 behavior)
struct LFODestination {
  std::string param_name;  // Parameter being modulated
  double depth;            // Modulation depth (0.0-1.0)

  LFODestination() : param_name(""), depth(1.0) {}
  LFODestination(const std::string& name, double d) : param_name(name), depth(d) {}
};

struct LFOState {
  std::vector<LFODestination> destinations;      // Active destinations (no limit)

  LFOState() {}
};

// Main object struct
typedef struct _ec2 {
  t_pxobject ob;  // MUST be first

  // Output configuration
  long outputs;
  long mc_mode;
  std::vector<void*>* signal_outlets;
  void* osc_outlet;

  // EC2 engine
  ec2::GranularEngine* engine;

  // OSC buffers
  std::vector<unsigned char>* osc_bundle_buffer;
  std::vector<unsigned char>* input_buffer;
  bool suppress_osc_output;

  // Basic synthesis parameters
  double grain_rate;
  double async;
  double intermittency;
  double streams;
  double playback_rate;
  double grain_duration;
  double envelope_shape;
  double amplitude;

  // Filtering
  double filter_freq;
  double resonance;

  // Spatial/scanning
  double stereo_pan;
  double scan_start;
  double scan_range;
  double scan_speed;

  // Deviation parameters (14 total)
  double grain_rate_dev;
  double async_dev;
  double intermittency_dev;
  double streams_dev;
  double playback_dev;
  double duration_dev;
  double envelope_dev;
  double pan_dev;
  double amp_dev;
  double filterfreq_dev;
  double resonance_dev;
  double scanstart_dev;
  double scanrange_dev;
  double scanspeed_dev;

  // LFO modulation system (6 LFOs, each can modulate up to 8 parameters)
  LFOState lfo_states[6];        // LFO1-LFO6 states

  // LFO base parameters (24 total: 6 LFOs × 4 params)
  // Stored here so they can be modulated by other LFOs
  int lfo1_shape, lfo2_shape, lfo3_shape, lfo4_shape, lfo5_shape, lfo6_shape;
  double lfo1_rate, lfo2_rate, lfo3_rate, lfo4_rate, lfo5_rate, lfo6_rate;
  int lfo1_polarity, lfo2_polarity, lfo3_polarity, lfo4_polarity, lfo5_polarity, lfo6_polarity;
  double lfo1_duty, lfo2_duty, lfo3_duty, lfo4_duty, lfo5_duty, lfo6_duty;

  // Spatial allocation parameters (11 total + weights)
  long alloc_mode;       // 0-7
  long fixed_channel;    // 1-16
  long rr_step;          // 1-16
  double random_spread;          // 0.0-1.0 (mode 2: random)
  double random_spread_weighted; // 0.0-1.0 (mode 3: weighted)
  double spatial_corr;           // 0.0-1.0 (mode 2: random)
  double spatial_corr_weighted;  // 0.0-1.0 (mode 3: weighted)
  double pitch_min;      // 20-20000 Hz (Pitch-map mode 5)
  double pitch_max;      // 20-20000 Hz (Pitch-map mode 5)
  double dist_freq_min;  // 20-20000 Hz (Distance mode 7: maps to far)
  double dist_freq_max;  // 20-20000 Hz (Distance mode 7: maps to near)
  long traj_shape;       // 0-5: 0=Sine, 1=Saw, 2=Triangle, 3=Random, 4=Spiral, 5=Pendulum
  double traj_rate;      // 0.001-100.0 Hz
  double traj_depth;     // 0.0-1.0
  double spiral_factor;  // 0.0-1.0: transforms Circular into Spiral (0=pure circle, 1=tight spiral)
  double pendulum_decay; // 0.0-1.0: damping factor for pendulum oscillation
  std::vector<double>* channel_weights;  // Weighted mode: per-channel weights (auto-normalized)

  // Buffer management
  t_symbol* buffer_name;
  t_buffer_ref* buffer_ref;  // Reference to monitor buffer~ changes
  long sound_file;

  // Signal inputs
  double* scan_signal;
  double* rate_signal;
  double* playback_signal;

  // Parameter window (JUCE)
  ec2::ParameterWindow* param_window;

  // Visualization settings
  long grain_vis_count;  // Max number of grain positions to output (default 32, max 2048)

  // Pre-allocated audio buffers (Priority 1 optimization)
  float** audio_buffers;      // Pre-allocated output buffers
  long audio_buffer_size;     // Current buffer size (sampleframes)
  long audio_buffer_channels; // Number of channels allocated

  // Parameter update optimization (Priority 2)
  // volatile prevents the compiler from caching this in a register across
  // the message-thread/audio-thread boundary
  volatile bool params_dirty;  // Flag to track if parameters need update

  // Signal inlet connectivity flags (set in dsp64, read in perform64)
  short inlet_connected[3];   // 1=signal connected: [0]=scan, [1]=rate, [2]=playback
  float* signal_conv_bufs[3]; // Float conversion buffers for double->float (allocated in dsp64)

} t_ec2;

// Global class pointer
static t_class* ec2_class = nullptr;

// Function declarations
void* ec2_new(t_symbol* s, long argc, t_atom* argv);
void ec2_free(t_ec2* x);
void ec2_assist(t_ec2* x, void* b, long m, long a, char* s);
void ec2_dblclick(t_ec2* x);
void ec2_showbuffer(t_ec2* x);
void ec2_clear(t_ec2* x);
t_max_err ec2_notify(t_ec2* x, t_symbol* s, t_symbol* msg, void* sender, void* data);
void ec2_dsp64(t_ec2* x, t_object* dsp64, short* count, double samplerate, long maxvectorsize, long flags);
void ec2_perform64(t_ec2* x, t_object* dsp64, double** ins, long numins, double** outs, long numouts, long sampleframes, long flags, void* userparam);

// Message handlers - Basic synthesis
void ec2_grainrate(t_ec2* x, double v);
void ec2_async(t_ec2* x, double v);
void ec2_intermittency(t_ec2* x, double v);
void ec2_streams(t_ec2* x, double v);
void ec2_playback(t_ec2* x, double v);
void ec2_duration(t_ec2* x, double v);
void ec2_envelope(t_ec2* x, double v);
void ec2_amplitude(t_ec2* x, double v);

// Filtering
void ec2_filterfreq(t_ec2* x, double v);
void ec2_resonance(t_ec2* x, double v);

// Spatial
void ec2_pan(t_ec2* x, double v);
void ec2_scanstart(t_ec2* x, double v);
void ec2_scanrange(t_ec2* x, double v);
void ec2_scanspeed(t_ec2* x, double v);

// Sound file selection (polybuffer~ support)
void ec2_soundfile(t_ec2* x, long v);

// Deviation parameters
void ec2_grainrate_dev(t_ec2* x, double v);
void ec2_async_dev(t_ec2* x, double v);
void ec2_intermittency_dev(t_ec2* x, double v);
void ec2_streams_dev(t_ec2* x, double v);
void ec2_playback_dev(t_ec2* x, double v);
void ec2_duration_dev(t_ec2* x, double v);
void ec2_envelope_dev(t_ec2* x, double v);
void ec2_pan_dev(t_ec2* x, double v);
void ec2_amp_dev(t_ec2* x, double v);
void ec2_filterfreq_dev(t_ec2* x, double v);
void ec2_resonance_dev(t_ec2* x, double v);
void ec2_scanstart_dev(t_ec2* x, double v);
void ec2_scanrange_dev(t_ec2* x, double v);
void ec2_scanspeed_dev(t_ec2* x, double v);

// LFO modulation system (new map/unmap approach)
void ec2_lfo_map(t_ec2* x, t_symbol* s, long argc, t_atom* argv);
void ec2_lfo_unmap(t_ec2* x, t_symbol* s, long argc, t_atom* argv);
void ec2_lfo_depth(t_ec2* x, t_symbol* s, long argc, t_atom* argv);

// Helper functions for LFO routing
int ec2_find_lfo_destination(t_ec2* x, int lfo_num, const std::string& param_name);
int ec2_find_param_lfo_source(t_ec2* x, const std::string& param_name);
double ec2_get_lfo_modulation(t_ec2* x, const std::string& param_name);
void ec2_get_lfo_routing_for_engine(t_ec2* x, const std::string& param_name, int& lfo_source, double& depth);
void ec2_update_lfo_with_modulation(t_ec2* x, int lfo_index);

// Spatial allocation parameters (10 total - converted from attributes to messages)
void ec2_fixedchan(t_ec2* x, long v);
void ec2_rrstep(t_ec2* x, long v);
void ec2_randspread(t_ec2* x, double v);           // Mode 2: Random
void ec2_randspread_weighted(t_ec2* x, double v);  // Mode 3: Weighted
void ec2_spatialcorr(t_ec2* x, double v);
void ec2_pitchmin(t_ec2* x, double v);
void ec2_pitchmax(t_ec2* x, double v);
void ec2_distfreqmin(t_ec2* x, double v);  // Mode 7: Distance
void ec2_distfreqmax(t_ec2* x, double v);  // Mode 7: Distance
void ec2_trajshape(t_ec2* x, long v);
void ec2_trajrate(t_ec2* x, double v);
void ec2_trajdepth(t_ec2* x, double v);

// LFO parameters (24 total: 6 LFOs × 4 params each)
// shape and polarity are integers (long), rate and duty are floats (double)
void ec2_lfo1shape(t_ec2* x, long v);
void ec2_lfo1rate(t_ec2* x, double v);
void ec2_lfo1polarity(t_ec2* x, long v);
void ec2_lfo1duty(t_ec2* x, double v);
void ec2_lfo2shape(t_ec2* x, long v);
void ec2_lfo2rate(t_ec2* x, double v);
void ec2_lfo2polarity(t_ec2* x, long v);
void ec2_lfo2duty(t_ec2* x, double v);
void ec2_lfo3shape(t_ec2* x, long v);
void ec2_lfo3rate(t_ec2* x, double v);
void ec2_lfo3polarity(t_ec2* x, long v);
void ec2_lfo3duty(t_ec2* x, double v);
void ec2_lfo4shape(t_ec2* x, long v);
void ec2_lfo4rate(t_ec2* x, double v);
void ec2_lfo4polarity(t_ec2* x, long v);
void ec2_lfo4duty(t_ec2* x, double v);
void ec2_lfo5shape(t_ec2* x, long v);
void ec2_lfo5rate(t_ec2* x, double v);
void ec2_lfo5polarity(t_ec2* x, long v);
void ec2_lfo5duty(t_ec2* x, double v);
void ec2_lfo6shape(t_ec2* x, long v);
void ec2_lfo6rate(t_ec2* x, double v);
void ec2_lfo6polarity(t_ec2* x, long v);
void ec2_lfo6duty(t_ec2* x, double v);

// Spatial allocation attributes (use setter functions)
t_max_err ec2_allocmode_setter(t_ec2* x, void* attr, long argc, t_atom* argv);
void ec2_fixedchan(t_ec2* x, long v);
void ec2_rrstep(t_ec2* x, long v);
void ec2_randspread(t_ec2* x, double v);
void ec2_spatialcorr(t_ec2* x, double v);
void ec2_spatialcorr_weighted(t_ec2* x, double v);
void ec2_pitchmin(t_ec2* x, double v);
void ec2_pitchmax(t_ec2* x, double v);
void ec2_trajshape(t_ec2* x, long v);
void ec2_trajrate(t_ec2* x, double v);
void ec2_trajdepth(t_ec2* x, double v);
void ec2_spiral_factor(t_ec2* x, double v);
void ec2_pendulum_decay(t_ec2* x, double v);
void ec2_weights(t_ec2* x, t_symbol* s, long argc, t_atom* argv);

// Buffer management
void ec2_buffer(t_ec2* x, t_symbol* s);
t_max_err ec2_buffer_setter(t_ec2* x, void* attr, long argc, t_atom* argv);

// Special handlers
void ec2_fullpacket(t_ec2* x, t_symbol* s, long argc, t_atom* argv);
long ec2_multichanneloutputs(t_ec2* x, long index);
void ec2_osc_handler(t_ec2* x, t_symbol* s, long argc, t_atom* argv);

// Helper functions
void ec2_update_engine_params(t_ec2* x);
void ec2_send_osc_bundle(t_ec2* x);
void ec2_parse_osc_bundle(t_ec2* x, const unsigned char* data, size_t size);
void ec2_parse_osc_message(t_ec2* x, const unsigned char* data, size_t size);
void ec2_get_all_parameters(t_ec2* x, std::vector<ec2::ParameterInfo>& params);
void ec2_refresh_param_window(t_ec2* x);
void ec2_handle_osc_parameter(t_ec2* x, const std::string& param_name, double value);
std::shared_ptr<ec2::AudioBuffer<float>> ec2_load_buffer(const char* name);

// ==================================================================
// MAIN ENTRY POINT
// ==================================================================

extern "C" void ext_main(void* r) {
  t_class* c = class_new("ec2~",
                         (method)ec2_new,
                         (method)ec2_free,
                         sizeof(t_ec2),
                         nullptr,
                         A_GIMME,
                         0);

  // DSP
  class_addmethod(c, (method)ec2_dsp64, "dsp64", A_CANT, 0);

  // Multichannel support
  class_addmethod(c, (method)ec2_multichanneloutputs, "multichanneloutputs", A_CANT, 0);

  // FullPacket handler (CRITICAL: A_GIMME for udpreceive compatibility)
  class_addmethod(c, (method)ec2_fullpacket, "FullPacket", A_GIMME, 0);

  // Assist and UI
  class_addmethod(c, (method)ec2_assist, "assist", A_CANT, 0);
  class_addmethod(c, (method)ec2_dblclick, "dblclick", A_CANT, 0);
  class_addmethod(c, (method)ec2_showbuffer, "showbuffer", A_NOTHING, 0);
  class_addmethod(c, (method)ec2_clear, "clear", A_NOTHING, 0);
  class_addmethod(c, (method)ec2_notify, "notify", A_CANT, 0);

  // Basic synthesis parameters (float messages)
  class_addmethod(c, (method)ec2_grainrate, "grainrate", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_async, "async", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_intermittency, "intermittency", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_streams, "streams", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_playback, "playback", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_duration, "duration", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_envelope, "envelope", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_amplitude, "amp", A_FLOAT, 0);

  // Filtering
  class_addmethod(c, (method)ec2_filterfreq, "filterfreq", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_resonance, "resonance", A_FLOAT, 0);

  // Spatial
  class_addmethod(c, (method)ec2_pan, "pan", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_scanstart, "scanstart", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_scanrange, "scanrange", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_scanspeed, "scanspeed", A_FLOAT, 0);

  // Sound file selection (polybuffer~ support)
  class_addmethod(c, (method)ec2_soundfile, "soundfile", A_LONG, 0);

  // Deviation parameters
  class_addmethod(c, (method)ec2_grainrate_dev, "grainrate_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_async_dev, "async_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_intermittency_dev, "intermittency_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_streams_dev, "streams_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_playback_dev, "playback_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_duration_dev, "duration_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_envelope_dev, "envelope_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_pan_dev, "pan_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_amp_dev, "amp_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_filterfreq_dev, "filterfreq_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_resonance_dev, "resonance_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_scanstart_dev, "scanstart_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_scanrange_dev, "scanrange_dev", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_scanspeed_dev, "scanspeed_dev", A_FLOAT, 0);

  // LFO modulation system (new map/unmap messages)
  // Format: /lfo<N>_to_<param> map [depth]  or  /lfo<N>_to_<param> unmap
  // These are registered as typed messages with A_GIMME to accept variable arguments
  // Note: LFO routing messages (/lfo*_to_*) are handled via ec2_osc_handler -> ec2_lfo_map

  // Spatial allocation parameters (10 total - real-time control)
  class_addmethod(c, (method)ec2_fixedchan, "fixedchan", A_LONG, 0);
  class_addmethod(c, (method)ec2_rrstep, "rrstep", A_LONG, 0);
  class_addmethod(c, (method)ec2_randspread, "randspread", A_FLOAT, 0);                      // Mode 2: Random
  class_addmethod(c, (method)ec2_randspread_weighted, "randspread_weighted", A_FLOAT, 0);  // Mode 3: Weighted
  class_addmethod(c, (method)ec2_spatialcorr, "spatialcorr", A_FLOAT, 0);                    // Mode 2: Random
  class_addmethod(c, (method)ec2_spatialcorr_weighted, "spatialcorr_weighted", A_FLOAT, 0); // Mode 3: Weighted
  class_addmethod(c, (method)ec2_pitchmin, "pitchmin", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_pitchmax, "pitchmax", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_distfreqmin, "distfreqmin", A_FLOAT, 0);  // Mode 7: Distance
  class_addmethod(c, (method)ec2_distfreqmax, "distfreqmax", A_FLOAT, 0);  // Mode 7: Distance
  class_addmethod(c, (method)ec2_trajshape, "trajshape", A_LONG, 0);
  class_addmethod(c, (method)ec2_trajrate, "trajrate", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_trajdepth, "trajdepth", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_spiral_factor, "spiral_factor", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_pendulum_decay, "pendulum_decay", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_weights, "weights", A_GIMME, 0);

  // LFO parameters (24 total) - shape/polarity are integers (A_LONG), rate/duty are floats (A_FLOAT)
  class_addmethod(c, (method)ec2_lfo1shape, "/lfo1shape", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo1rate, "/lfo1rate", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo1polarity, "/lfo1polarity", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo1duty, "/lfo1duty", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo2shape, "/lfo2shape", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo2rate, "/lfo2rate", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo2polarity, "/lfo2polarity", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo2duty, "/lfo2duty", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo3shape, "/lfo3shape", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo3rate, "/lfo3rate", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo3polarity, "/lfo3polarity", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo3duty, "/lfo3duty", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo4shape, "/lfo4shape", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo4rate, "/lfo4rate", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo4polarity, "/lfo4polarity", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo4duty, "/lfo4duty", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo5shape, "/lfo5shape", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo5rate, "/lfo5rate", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo5polarity, "/lfo5polarity", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo5duty, "/lfo5duty", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo6shape, "/lfo6shape", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo6rate, "/lfo6rate", A_FLOAT, 0);
  class_addmethod(c, (method)ec2_lfo6polarity, "/lfo6polarity", A_LONG, 0);
  class_addmethod(c, (method)ec2_lfo6duty, "/lfo6duty", A_FLOAT, 0);

  // Buffer management - using attribute setter instead of message handler
  // (Attribute @buffer is registered below with CLASS_ATTR_SYM + setter)

  // Attributes - Output configuration
  // Note: outputs and mc cannot be changed at runtime - they require object recreation
  CLASS_ATTR_LONG(c, "outputs", 0, t_ec2, outputs);
  CLASS_ATTR_FILTER_CLIP(c, "outputs", 1, 16);
  CLASS_ATTR_LABEL(c, "outputs", 0, "Number of output channels (set at creation only)");
  CLASS_ATTR_SAVE(c, "outputs", 0);
  CLASS_ATTR_STYLE(c, "outputs", 0, "text");  // Text only, discourage runtime editing

  CLASS_ATTR_LONG(c, "mc", 0, t_ec2, mc_mode);
  CLASS_ATTR_STYLE_LABEL(c, "mc", 0, "onoff", "Multichannel mode (set at creation only)");
  CLASS_ATTR_SAVE(c, "mc", 0);

  // Spatial allocation mode attribute (set at creation or at runtime via setter)
  CLASS_ATTR_LONG(c, "allocmode", 0, t_ec2, alloc_mode);
  CLASS_ATTR_ACCESSORS(c, "allocmode", nullptr, ec2_allocmode_setter);
  CLASS_ATTR_FILTER_CLIP(c, "allocmode", 0, 7);
  CLASS_ATTR_LABEL(c, "allocmode", 0, "Spatial allocation mode (0-7)");
  CLASS_ATTR_SAVE(c, "allocmode", 0);

  // Note: allocation mode parameters (fixedchan, rrstep, etc.) are now MESSAGES
  // for real-time control - see message handlers above

  // Buffer attribute
  CLASS_ATTR_SYM(c, "buffer", 0, t_ec2, buffer_name);
  CLASS_ATTR_ACCESSORS(c, "buffer", nullptr, ec2_buffer_setter);
  CLASS_ATTR_LABEL(c, "buffer", 0, "Buffer~ name");
  CLASS_ATTR_SAVE(c, "buffer", 0);

  CLASS_ATTR_LONG(c, "soundfile", 0, t_ec2, sound_file);
  CLASS_ATTR_FILTER_CLIP(c, "soundfile", 0, 15);
  CLASS_ATTR_LABEL(c, "soundfile", 0, "Sound file index");
  CLASS_ATTR_SAVE(c, "soundfile", 0);

  // Visualization attribute: max grain positions to output
  CLASS_ATTR_LONG(c, "max_count", 0, t_ec2, grain_vis_count);
  CLASS_ATTR_FILTER_CLIP(c, "max_count", 1, 2048);  // 1 to max voices
  CLASS_ATTR_LABEL(c, "max_count", 0, "Max grain positions to output");
  CLASS_ATTR_SAVE(c, "max_count", 0);

  // Register "anything" handler LAST so specific handlers take precedence
  class_addmethod(c, (method)ec2_osc_handler, "anything", A_GIMME, 0);

  class_dspinit(c);
  class_register(CLASS_BOX, c);
  ec2_class = c;
}

// ==================================================================
// OBJECT LIFECYCLE
// ==================================================================

void* ec2_new(t_symbol* s, long argc, t_atom* argv) {
  t_ec2* x = (t_ec2*)object_alloc(ec2_class);

  // Initialize DSP
  dsp_setup((t_pxobject*)x, 3);  // 3 signal inlets: scan, rate, playback

  // Default values
  x->outputs = 2;
  x->mc_mode = 0;

  // Create C++ objects BEFORE attr_args_process (so callbacks can use engine)
  x->engine = new ec2::GranularEngine(2048);
  x->signal_outlets = new std::vector<void*>();
  x->osc_bundle_buffer = new std::vector<unsigned char>();
  x->input_buffer = new std::vector<unsigned char>();
  x->osc_outlet = nullptr;
  x->suppress_osc_output = false;

  // Initialize synthesis parameters to defaults
  x->grain_rate = 20.0;
  x->async = 0.0;
  x->intermittency = 0.0;
  x->streams = 1.0;
  x->playback_rate = 1.0;
  x->grain_duration = 100.0;
  x->envelope_shape = 0.5;
  x->amplitude = -6.0;  // EC2 original default: -6 dB
  x->filter_freq = 1000.0;
  x->resonance = 0.0;
  x->stereo_pan = 0.0;
  x->scan_start = 0.5;
  x->scan_range = 0.5;  // EC2 original default: 0.5 (-1 to 1 range)
  x->scan_speed = 1.0;

  // Initialize deviation parameters to 0
  x->grain_rate_dev = 0.0;
  x->async_dev = 0.0;
  x->intermittency_dev = 0.0;
  x->streams_dev = 0.0;
  x->playback_dev = 0.0;
  x->duration_dev = 0.0;
  x->envelope_dev = 0.0;
  x->pan_dev = 0.0;
  x->amp_dev = 0.0;
  x->filterfreq_dev = 0.0;
  x->resonance_dev = 0.0;
  x->scanstart_dev = 0.0;
  x->scanrange_dev = 0.0;
  x->scanspeed_dev = 0.0;

  // Initialize LFO states (6 LFOs with empty destinations)
  // No global depth anymore - each parameter has its own depth
  for (int i = 0; i < 6; i++) {
    x->lfo_states[i].destinations.clear();
  }

  // Initialize LFO base parameters (defaults match EC2 engine defaults)
  x->lfo1_shape = x->lfo2_shape = x->lfo3_shape = x->lfo4_shape = x->lfo5_shape = x->lfo6_shape = 0;  // Sine
  x->lfo1_rate = x->lfo2_rate = x->lfo3_rate = x->lfo4_rate = x->lfo5_rate = x->lfo6_rate = 1.0;
  x->lfo1_polarity = x->lfo2_polarity = x->lfo3_polarity = x->lfo4_polarity = x->lfo5_polarity = x->lfo6_polarity = 0;  // Bipolar
  x->lfo1_duty = x->lfo2_duty = x->lfo3_duty = x->lfo4_duty = x->lfo5_duty = x->lfo6_duty = 0.5;

  // Initialize spatial allocation to defaults
  x->alloc_mode = 1;  // roundrobin
  x->fixed_channel = 1;  // 1-16 (user-facing channel numbers)
  x->rr_step = 1;
  x->random_spread = 0.0;           // Mode 2: Random
  x->random_spread_weighted = 0.0;  // Mode 3: Weighted
  x->spatial_corr = 0.0;            // Mode 2: Random
  x->spatial_corr_weighted = 0.0;   // Mode 3: Weighted
  x->pitch_min = 20.0;
  x->pitch_max = 20000.0;
  x->dist_freq_min = 20.0;
  x->dist_freq_max = 20000.0;
  x->traj_shape = 0;
  x->traj_rate = 0.5;
  x->traj_depth = 1.0;
  x->spiral_factor = 0.0;     // Pure circular by default
  x->pendulum_decay = 0.1;    // Light damping by default
  x->channel_weights = new std::vector<double>();  // Empty by default

  x->buffer_name = gensym("");
  x->buffer_ref = nullptr;
  x->sound_file = 0;

  // Visualization settings
  x->grain_vis_count = 32;  // Default: output up to 32 grain positions

  // Pre-allocated buffers (will be allocated in dsp64)
  x->audio_buffers = nullptr;
  x->audio_buffer_size = 0;
  x->audio_buffer_channels = 0;

  x->inlet_connected[0] = x->inlet_connected[1] = x->inlet_connected[2] = 0;
  x->signal_conv_bufs[0] = x->signal_conv_bufs[1] = x->signal_conv_bufs[2] = nullptr;

  // Parameter optimization
  x->params_dirty = true;  // Force initial update

  // Create parameter window
  x->param_window = new ec2::ParameterWindow((t_object*)x);

  // Parse first argument as buffer name (if provided and not an attribute)
  if (argc > 0 && atom_gettype(argv) == A_SYM) {
    t_symbol* first_arg = atom_getsym(argv);
    // Check if it's not an attribute (doesn't start with @)
    if (first_arg->s_name[0] != '@') {
      x->buffer_name = first_arg;

      // Create buffer_ref to monitor buffer~ changes
      x->buffer_ref = buffer_ref_new((t_object*)x, first_arg);

      // Load the buffer
      auto audio_buf = ec2_buffer_helper::loadFromMaxBuffer(first_arg->s_name);
      if (audio_buf) {
        x->engine->setAudioBuffer(audio_buf, 0);
      }
      // Skip first arg for attr_args_process
      argc--;
      argv++;
    }
  }

  // Process remaining attributes AFTER engine is created
  attr_args_process(x, argc, argv);

  // Create outlets (right to left in Max)
  x->osc_outlet = outlet_new(x, nullptr);  // Rightmost: OSC messages

  if (x->mc_mode == 1) {
    // MC mode: ONE multichannelsignal outlet
    void* sig_outlet = outlet_new(x, "multichannelsignal");
    x->signal_outlets->push_back(sig_outlet);
    object_attr_setlong(sig_outlet, gensym("chans"), x->outputs);
  } else {
    // Separated mode: N signal outlets (right to left)
    for (int i = x->outputs - 1; i >= 0; --i) {
      void* sig_outlet = outlet_new(x, "signal");
      x->signal_outlets->insert(x->signal_outlets->begin(), sig_outlet);
    }
  }

  // Initialize engine
  x->engine->initialize(sys_getsr());
  ec2_update_engine_params(x);

  // Initialize all 6 LFOs on the engine with their default values
  for (int i = 0; i < 6; i++) {
    ec2_update_lfo_with_modulation(x, i);
  }

  // Print banner on first instantiation only
  static bool banner_printed = false;
  if (!banner_printed) {
    // Extract year from build date for copyright
    std::string build_date(EC2_BUILD_DATE);
    std::string year = build_date.substr(build_date.length() - 4);  // Last 4 chars = year

    post("——————————————————————————————————————————————————————————————————");
    post("ec2~ version %s (compiled %s %s)", EC2_VERSION, EC2_BUILD_DATE, EC2_BUILD_TIME);
    post("based on EmissionControl2 by Curtis Roads, Jack Kilgore, Rodney DuPlessis");
    post("Max port & multichannel spatial audio by Alessandro Anatrini ©%s", year.c_str());
    post("——————————————————————————————————————————————————————————————————");
    banner_printed = true;
  }

  return x;
}

void ec2_free(t_ec2* x) {
  dsp_free((t_pxobject*)x);

  // Free pre-allocated audio buffers
  if (x->audio_buffers) {
    for (long i = 0; i < x->audio_buffer_channels; ++i) {
      if (x->audio_buffers[i]) {
        delete[] x->audio_buffers[i];
      }
    }
    delete[] x->audio_buffers;
  }

  for (int i = 0; i < 3; ++i) {
    delete[] x->signal_conv_bufs[i];
    x->signal_conv_bufs[i] = nullptr;
  }

  if (x->buffer_ref) object_free(x->buffer_ref);
  if (x->param_window) delete x->param_window;
  if (x->engine) delete x->engine;
  if (x->signal_outlets) delete x->signal_outlets;
  if (x->osc_bundle_buffer) delete x->osc_bundle_buffer;
  if (x->input_buffer) delete x->input_buffer;
  if (x->channel_weights) delete x->channel_weights;
}

void ec2_assist(t_ec2* x, void* b, long m, long a, char* s) {
  if (m == ASSIST_INLET) {
    switch (a) {
      case 0: snprintf(s, 256, "(signal) Scan position"); break;
      case 1: snprintf(s, 256, "(signal) Grain rate (Hz)"); break;
      case 2: snprintf(s, 256, "(signal) Playback rate"); break;
    }
  } else {
    if (a < x->outputs) {
      snprintf(s, 256, "(signal) Audio out %ld", a + 1);
    } else {
      snprintf(s, 256, "(OSC) Parameters");
    }
  }
}

// Helper to refresh parameter window if visible
void ec2_refresh_param_window(t_ec2* x) {
  if (x->param_window && x->param_window->isVisible()) {
    std::vector<ec2::ParameterInfo> params;
    ec2_get_all_parameters(x, params);
    x->param_window->updateAllParameters(params);
  }
}

// Helper function to get ALL parameters
void ec2_get_all_parameters(t_ec2* x, std::vector<ec2::ParameterInfo>& params) {
  params.clear();

  // Synthesis
  params.push_back({"grainrate", "Synthesis", x->grain_rate, 0.1, 500.0, "Grain emission rate (Hz)", false});
  params.push_back({"async", "Synthesis", x->async, 0.0, 1.0, "Asynchronicity", false});
  params.push_back({"intermittency", "Synthesis", x->intermittency, 0.0, 1.0, "Intermittency", false});
  params.push_back({"streams", "Synthesis", x->streams, 1.0, 20.0, "Number of streams", false});
  params.push_back({"playback", "Synthesis", x->playback_rate, -32.0, 32.0, "Playback rate", false});
  params.push_back({"duration", "Synthesis", x->grain_duration, 0.046, 10000.0, "Duration (ms)", false});
  params.push_back({"envelope", "Synthesis", x->envelope_shape, 0.0, 1.0, "Envelope shape", false});
  params.push_back({"amp", "Synthesis", x->amplitude, -180.0, 48.0, "Amplitude (dB)", false});

  // Filtering
  params.push_back({"filterfreq", "Filtering", x->filter_freq, 20.0, 24000.0, "Filter frequency (Hz)", false});
  params.push_back({"resonance", "Filtering", x->resonance, 0.0, 1.0, "Resonance", false});

  // Spatial
  params.push_back({"pan", "Spatial", x->stereo_pan, -1.0, 1.0, "Pan position", false});
  params.push_back({"scanstart", "Spatial", x->scan_start, 0.0, 1.0, "Scan start", false});
  params.push_back({"scanrange", "Spatial", x->scan_range, -1.0, 1.0, "Scan range", false});
  params.push_back({"scanspeed", "Spatial", x->scan_speed, -32.0, 32.0, "Scan speed", false});

  // Deviations
  params.push_back({"grainrate_dev", "Deviations", x->grain_rate_dev, 0.0, 250.0, "Grain rate deviation (Hz)", false});
  params.push_back({"async_dev", "Deviations", x->async_dev, 0.0, 0.5, "Async deviation", false});
  params.push_back({"intermittency_dev", "Deviations", x->intermittency_dev, 0.0, 0.5, "Intermittency deviation", false});
  params.push_back({"streams_dev", "Deviations", x->streams_dev, 0.0, 10.0, "Streams deviation", false});
  params.push_back({"playback_dev", "Deviations", x->playback_dev, 0.0, 16.0, "Playback rate deviation", false});
  params.push_back({"duration_dev", "Deviations", x->duration_dev, 0.0, 5000.0, "Duration deviation (ms)", false});
  params.push_back({"envelope_dev", "Deviations", x->envelope_dev, 0.0, 0.5, "Envelope shape deviation", false});
  params.push_back({"pan_dev", "Deviations", x->pan_dev, 0.0, 1.0, "Pan deviation", false});
  params.push_back({"amp_dev", "Deviations", x->amp_dev, 0.0, 24.0, "Amplitude deviation (dB)", false});
  params.push_back({"filterfreq_dev", "Deviations", x->filterfreq_dev, 0.0, 12000.0, "Filter freq deviation (Hz)", false});
  params.push_back({"resonance_dev", "Deviations", x->resonance_dev, 0.0, 0.5, "Resonance deviation", false});
  params.push_back({"scanstart_dev", "Deviations", x->scanstart_dev, 0.0, 0.5, "Scan start deviation", false});
  params.push_back({"scanrange_dev", "Deviations", x->scanrange_dev, 0.0, 0.5, "Scan range deviation", false});
  params.push_back({"scanspeed_dev", "Deviations", x->scanspeed_dev, 0.0, 16.0, "Scan speed deviation", false});

  // Spatial Allocation
  params.push_back({"allocmode", "Allocation", (double)x->alloc_mode, 0.0, 7.0, "Allocation mode", true});
  params.push_back({"fixedchan", "Allocation", (double)x->fixed_channel, 1.0, 16.0, "Fixed channel", true});
  params.push_back({"rrstep", "Allocation", (double)x->rr_step, 1.0, 16.0, "Round-robin step", true});
  params.push_back({"randspread", "Allocation", x->random_spread, 0.0, 1.0, "Random spread (mode 2)", false});
  params.push_back({"randspread_weighted", "Allocation", x->random_spread_weighted, 0.0, 1.0, "Random spread (mode 3)", false});
  params.push_back({"spatialcorr", "Allocation", x->spatial_corr, 0.0, 1.0, "Spatial corr (mode 2)", false});
  params.push_back({"spatialcorr_weighted", "Allocation", x->spatial_corr_weighted, 0.0, 1.0, "Spatial corr (mode 3)", false});
  params.push_back({"pitchmin", "Allocation", x->pitch_min, 20.0, 20000.0, "Pitch min Hz (mode 5)", false});
  params.push_back({"pitchmax", "Allocation", x->pitch_max, 20.0, 20000.0, "Pitch max Hz (mode 5)", false});
  params.push_back({"distfreqmin", "Allocation", x->dist_freq_min, 20.0, 20000.0, "Dist freq min Hz (mode 7)", false});
  params.push_back({"distfreqmax", "Allocation", x->dist_freq_max, 20.0, 20000.0, "Dist freq max Hz (mode 7)", false});
  params.push_back({"trajshape", "Allocation", (double)x->traj_shape, 0.0, 5.0, "Trajectory shape", true});
  params.push_back({"trajrate", "Allocation", x->traj_rate, 0.001, 100.0, "Trajectory rate (Hz)", false});
  params.push_back({"trajdepth", "Allocation", x->traj_depth, 0.0, 1.0, "Trajectory depth", false});
  params.push_back({"spiral_factor", "Allocation", x->spiral_factor, 0.0, 1.0, "Spiral factor", false});
  params.push_back({"pendulum_decay", "Allocation", x->pendulum_decay, 0.0, 1.0, "Pendulum decay", false});

  // LFOs
  params.push_back({"lfo1shape", "LFO1", (double)x->lfo1_shape, 0.0, 4.0, "Shape", true});
  params.push_back({"lfo1rate", "LFO1", x->lfo1_rate, 0.001, 100.0, "Rate (Hz)", false});
  params.push_back({"lfo1polarity", "LFO1", (double)x->lfo1_polarity, 0.0, 2.0, "Polarity", true});
  params.push_back({"lfo1duty", "LFO1", x->lfo1_duty, 0.0, 1.0, "Duty cycle", false});

  params.push_back({"lfo2shape", "LFO2", (double)x->lfo2_shape, 0.0, 4.0, "Shape", true});
  params.push_back({"lfo2rate", "LFO2", x->lfo2_rate, 0.001, 100.0, "Rate (Hz)", false});
  params.push_back({"lfo2polarity", "LFO2", (double)x->lfo2_polarity, 0.0, 2.0, "Polarity", true});
  params.push_back({"lfo2duty", "LFO2", x->lfo2_duty, 0.0, 1.0, "Duty cycle", false});

  params.push_back({"lfo3shape", "LFO3", (double)x->lfo3_shape, 0.0, 4.0, "Shape", true});
  params.push_back({"lfo3rate", "LFO3", x->lfo3_rate, 0.001, 100.0, "Rate (Hz)", false});
  params.push_back({"lfo3polarity", "LFO3", (double)x->lfo3_polarity, 0.0, 2.0, "Polarity", true});
  params.push_back({"lfo3duty", "LFO3", x->lfo3_duty, 0.0, 1.0, "Duty cycle", false});

  params.push_back({"lfo4shape", "LFO4", (double)x->lfo4_shape, 0.0, 4.0, "Shape", true});
  params.push_back({"lfo4rate", "LFO4", x->lfo4_rate, 0.001, 100.0, "Rate (Hz)", false});
  params.push_back({"lfo4polarity", "LFO4", (double)x->lfo4_polarity, 0.0, 2.0, "Polarity", true});
  params.push_back({"lfo4duty", "LFO4", x->lfo4_duty, 0.0, 1.0, "Duty cycle", false});

  params.push_back({"lfo5shape", "LFO5", (double)x->lfo5_shape, 0.0, 4.0, "Shape", true});
  params.push_back({"lfo5rate", "LFO5", x->lfo5_rate, 0.001, 100.0, "Rate (Hz)", false});
  params.push_back({"lfo5polarity", "LFO5", (double)x->lfo5_polarity, 0.0, 2.0, "Polarity", true});
  params.push_back({"lfo5duty", "LFO5", x->lfo5_duty, 0.0, 1.0, "Duty cycle", false});

  params.push_back({"lfo6shape", "LFO6", (double)x->lfo6_shape, 0.0, 4.0, "Shape", true});
  params.push_back({"lfo6rate", "LFO6", x->lfo6_rate, 0.001, 100.0, "Rate (Hz)", false});
  params.push_back({"lfo6polarity", "LFO6", (double)x->lfo6_polarity, 0.0, 2.0, "Polarity", true});
  params.push_back({"lfo6duty", "LFO6", x->lfo6_duty, 0.0, 1.0, "Duty cycle", false});

  // Buffer information
  if (x->buffer_name && x->buffer_name != gensym("")) {
    // For regular buffer~, display buffer name (soundfile is only for polybuffer~)
    // Since we can't store strings in ParameterInfo.value (which is double),
    // we'll use a special encoding or just show 1.0 to indicate buffer is loaded
    params.push_back({"buffer", "Buffer", 1.0, 0.0, 1.0, x->buffer_name->s_name, false});
  } else {
    params.push_back({"buffer", "Buffer", 0.0, 0.0, 1.0, "No buffer loaded", false});
  }
}

void ec2_dblclick(t_ec2* x) {
  if (x->param_window) {
    if (x->param_window->isVisible()) {
      x->param_window->closeWindow();
    } else {
      std::vector<ec2::ParameterInfo> params;
      ec2_get_all_parameters(x, params);
      x->param_window->updateAllParameters(params);
      x->param_window->openWindow();
    }
  }
}

void ec2_showbuffer(t_ec2* x) {
  if (!x->buffer_name || x->buffer_name == gensym("")) {
    object_error((t_object*)x, "no buffer set");
    return;
  }

  t_buffer_ref* buf_ref = buffer_ref_new((t_object*)x, x->buffer_name);
  if (!buf_ref) {
    object_error((t_object*)x, "buffer '%s' not found", x->buffer_name->s_name);
    return;
  }

  t_buffer_obj* buffer = buffer_ref_getobject(buf_ref);
  if (buffer) {
    mess0(buffer, gensym("dblclick"));
  }

  object_free(buf_ref);
}

// Stop all active grains immediately. Deferred to the audio thread
// (the voice pool must not be modified from the message thread)
void ec2_clear(t_ec2* x) {
  if (x->engine) x->engine->requestStopAllGrains();
}

t_max_err ec2_notify(t_ec2* x, t_symbol* s, t_symbol* msg, void* sender, void* data) {
  if (msg == gensym("buffer_modified") || msg == gensym("globalsymbol_binding")) {
    if (x->buffer_name && x->buffer_name != gensym("")) {
      auto audio_buf = ec2_buffer_helper::loadFromMaxBuffer(x->buffer_name->s_name);
      if (audio_buf) {
        x->engine->setAudioBuffer(audio_buf, 0);
        x->params_dirty = true;
      }
    }
  }

  return MAX_ERR_NONE;
}

// ==================================================================
// DSP
// ==================================================================

void ec2_dsp64(t_ec2* x, t_object* dsp64, short* count, double samplerate, long maxvectorsize, long flags) {
  x->engine->setSampleRate(samplerate);

  // Pre-allocate audio buffers if needed (Priority 1 optimization)
  // Reallocate if size or channel count changed
  if (x->audio_buffer_size != maxvectorsize || x->audio_buffer_channels != x->outputs) {
    // Free old buffers
    if (x->audio_buffers) {
      for (long i = 0; i < x->audio_buffer_channels; ++i) {
        if (x->audio_buffers[i]) {
          delete[] x->audio_buffers[i];
        }
      }
      delete[] x->audio_buffers;
    }

    // Allocate new buffers
    x->audio_buffers = new float*[x->outputs];
    for (long i = 0; i < x->outputs; ++i) {
      x->audio_buffers[i] = new float[maxvectorsize];
    }
    x->audio_buffer_size = maxvectorsize;
    x->audio_buffer_channels = x->outputs;
  }

  // Store signal inlet connectivity
  x->inlet_connected[0] = count[0];  // scan position inlet
  x->inlet_connected[1] = count[1];  // grain rate inlet
  x->inlet_connected[2] = count[2];  // playback rate inlet

  // Allocate/reallocate signal conversion buffers (double→float)
  for (int i = 0; i < 3; ++i) {
    delete[] x->signal_conv_bufs[i];
    x->signal_conv_bufs[i] = new float[maxvectorsize]();
  }

  // Force parameter update on DSP start
  x->params_dirty = true;

  object_method(dsp64, gensym("dsp_add64"), x, ec2_perform64, 0, nullptr);
}

void ec2_perform64(t_ec2* x, t_object* dsp64, double** ins, long numins, double** outs, long numouts, long sampleframes, long flags, void* userparam) {
#ifdef __SSE3__
  _MM_SET_FLUSH_ZERO_MODE(_MM_FLUSH_ZERO_ON);
  _MM_SET_DENORMALS_ZERO_MODE(_MM_DENORMALS_ZERO_ON);
#endif

  // Priority 2: Only update engine parameters when dirty
  if (x->params_dirty) {
    ec2_update_engine_params(x);
    x->params_dirty = false;
  }

  // Clear pre-allocated buffers
  for (long i = 0; i < x->audio_buffer_channels; ++i) {
    memset(x->audio_buffers[i], 0, sampleframes * sizeof(float));
  }

  // Convert signal inlets from double to float when connected
  float* scan_in = nullptr;
  float* rate_in = nullptr;
  float* playback_in = nullptr;

  if (x->inlet_connected[0] && x->signal_conv_bufs[0]) {
    for (long i = 0; i < sampleframes; ++i)
      x->signal_conv_bufs[0][i] = static_cast<float>(ins[0][i]);
    scan_in = x->signal_conv_bufs[0];
  }
  if (x->inlet_connected[1] && x->signal_conv_bufs[1]) {
    for (long i = 0; i < sampleframes; ++i)
      x->signal_conv_bufs[1][i] = static_cast<float>(ins[1][i]);
    rate_in = x->signal_conv_bufs[1];
  }
  if (x->inlet_connected[2] && x->signal_conv_bufs[2]) {
    for (long i = 0; i < sampleframes; ++i)
      x->signal_conv_bufs[2][i] = static_cast<float>(ins[2][i]);
    playback_in = x->signal_conv_bufs[2];
  }

  // Process audio through engine using pre-allocated buffers
  x->engine->processWithSignals(x->audio_buffers, x->outputs, sampleframes,
                                scan_in, rate_in, playback_in);

  // Copy to Max outputs and convert to double
  for (long ch = 0; ch < x->outputs && ch < numouts; ++ch) {
    for (long i = 0; i < sampleframes; ++i) {
      outs[ch][i] = x->audio_buffers[ch][i];
    }
  }
}

// ==================================================================
// MULTICHANNEL SUPPORT
// ==================================================================

long ec2_multichanneloutputs(t_ec2* x, long index) {
  if (index == 0 && x->mc_mode == 1) {
    return x->outputs;
  }
  return 0;
}

// ==================================================================
// MESSAGE HANDLERS - BASIC SYNTHESIS
// ==================================================================

void ec2_grainrate(t_ec2* x, double v) {
  x->grain_rate = std::max(0.1, std::min(500.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_async(t_ec2* x, double v) {
  x->async = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_intermittency(t_ec2* x, double v) {
  x->intermittency = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_streams(t_ec2* x, double v) {
  x->streams = std::max(1.0, std::min(20.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_playback(t_ec2* x, double v) {
  x->playback_rate = std::max(-32.0, std::min(32.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_duration(t_ec2* x, double v) {
  x->grain_duration = std::max(0.046, std::min(10000.0, v));  // EC2 original: 0.046-10000 ms
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_envelope(t_ec2* x, double v) {
  x->envelope_shape = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_amplitude(t_ec2* x, double v) {
  x->amplitude = std::max(-180.0, std::min(48.0, v));  // EC2 original: dB range -180 to 48
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// ==================================================================
// FILTERING
// ==================================================================

void ec2_filterfreq(t_ec2* x, double v) {
  x->filter_freq = std::max(20.0, std::min(24000.0, v));  // EC2 original: 20-24000 Hz
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_resonance(t_ec2* x, double v) {
  x->resonance = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// ==================================================================
// SPATIAL/SCANNING
// ==================================================================

void ec2_pan(t_ec2* x, double v) {
  x->stereo_pan = std::max(-1.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_scanstart(t_ec2* x, double v) {
  x->scan_start = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_scanrange(t_ec2* x, double v) {
  x->scan_range = std::max(-1.0, std::min(1.0, v));  // EC2 original: -1 to 1 (negative = reverse)
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_scanspeed(t_ec2* x, double v) {
  x->scan_speed = std::max(-32.0, std::min(32.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// ==================================================================
// SOUND FILE SELECTION (for polybuffer~ support)
// ==================================================================

void ec2_soundfile(t_ec2* x, long v) {
  x->sound_file = std::max(0L, std::min(15L, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// ==================================================================
// DEVIATION PARAMETERS (14 total)
// ==================================================================

void ec2_grainrate_dev(t_ec2* x, double v) {
  x->grain_rate_dev = std::max(0.0, std::min(250.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_async_dev(t_ec2* x, double v) {
  x->async_dev = std::max(0.0, std::min(0.5, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_intermittency_dev(t_ec2* x, double v) {
  x->intermittency_dev = std::max(0.0, std::min(0.5, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_streams_dev(t_ec2* x, double v) {
  x->streams_dev = std::max(0.0, std::min(10.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_playback_dev(t_ec2* x, double v) {
  x->playback_dev = std::max(0.0, std::min(16.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_duration_dev(t_ec2* x, double v) {
  x->duration_dev = std::max(0.0, std::min(5000.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_envelope_dev(t_ec2* x, double v) {
  x->envelope_dev = std::max(0.0, std::min(0.5, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_pan_dev(t_ec2* x, double v) {
  x->pan_dev = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_amp_dev(t_ec2* x, double v) {
  x->amp_dev = std::max(0.0, std::min(24.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_filterfreq_dev(t_ec2* x, double v) {
  x->filterfreq_dev = std::max(0.0, std::min(12000.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_resonance_dev(t_ec2* x, double v) {
  x->resonance_dev = std::max(0.0, std::min(0.5, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_scanstart_dev(t_ec2* x, double v) {
  x->scanstart_dev = std::max(0.0, std::min(0.5, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_scanrange_dev(t_ec2* x, double v) {
  x->scanrange_dev = std::max(0.0, std::min(0.5, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_scanspeed_dev(t_ec2* x, double v) {
  x->scanspeed_dev = std::max(0.0, std::min(16.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// ==================================================================
// LFO PARAMETERS (24 total: 6 LFOs × 4 params)
// ==================================================================

// Helper function to apply LFO-to-LFO modulation and update engine
// This allows one LFO to modulate another LFO's parameters
void ec2_update_lfo_with_modulation(t_ec2* x, int lfo_index) {
  if (lfo_index < 0 || lfo_index >= 6) return;

  auto lfo = x->engine->getLFO(lfo_index);
  if (!lfo) return;

  // Get base values based on LFO index
  int base_shape, base_polarity;
  double base_rate, base_duty;

  switch (lfo_index) {
    case 0: base_shape = x->lfo1_shape; base_rate = x->lfo1_rate; base_polarity = x->lfo1_polarity; base_duty = x->lfo1_duty; break;
    case 1: base_shape = x->lfo2_shape; base_rate = x->lfo2_rate; base_polarity = x->lfo2_polarity; base_duty = x->lfo2_duty; break;
    case 2: base_shape = x->lfo3_shape; base_rate = x->lfo3_rate; base_polarity = x->lfo3_polarity; base_duty = x->lfo3_duty; break;
    case 3: base_shape = x->lfo4_shape; base_rate = x->lfo4_rate; base_polarity = x->lfo4_polarity; base_duty = x->lfo4_duty; break;
    case 4: base_shape = x->lfo5_shape; base_rate = x->lfo5_rate; base_polarity = x->lfo5_polarity; base_duty = x->lfo5_duty; break;
    case 5: base_shape = x->lfo6_shape; base_rate = x->lfo6_rate; base_polarity = x->lfo6_polarity; base_duty = x->lfo6_duty; break;
    default: return;
  }

  // Get LFO modulation for each parameter (from OTHER LFOs only - no self-modulation)
  std::string lfo_num_str = std::to_string(lfo_index + 1);
  double shape_mod = ec2_get_lfo_modulation(x, "lfo" + lfo_num_str + "shape");
  double rate_mod = ec2_get_lfo_modulation(x, "lfo" + lfo_num_str + "rate");
  double polarity_mod = ec2_get_lfo_modulation(x, "lfo" + lfo_num_str + "polarity");
  double duty_mod = ec2_get_lfo_modulation(x, "lfo" + lfo_num_str + "duty");

  // Apply modulation
  // For discrete params (shape, polarity): add offset based on LFO value
  // For continuous params (rate, duty): multiply by (1.0 + lfo_mod)
  int modulated_shape = base_shape + static_cast<int>(shape_mod * 4);
  modulated_shape = std::max(0, std::min(4, modulated_shape));

  double modulated_rate = base_rate * (1.0 + rate_mod);
  modulated_rate = std::max(0.001, std::min(100.0, modulated_rate));

  int modulated_polarity = base_polarity + static_cast<int>(polarity_mod * 2);
  modulated_polarity = std::max(0, std::min(2, modulated_polarity));

  double modulated_duty = base_duty * (1.0 + duty_mod);
  modulated_duty = std::max(0.0, std::min(1.0, modulated_duty));

  // Update engine
  lfo->setShape(static_cast<ec2::LFOShape>(modulated_shape));
  lfo->setFrequency(modulated_rate);
  lfo->setPolarity(static_cast<ec2::LFOPolarity>(modulated_polarity));
  lfo->setDuty(modulated_duty);
}

// LFO 1
void ec2_lfo1shape(t_ec2* x, long v) {
  x->lfo1_shape = std::max(0L, std::min(4L, v));
  ec2_update_lfo_with_modulation(x, 0);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo1rate(t_ec2* x, double v) {
  x->lfo1_rate = std::max(0.001, std::min(100.0, v));
  ec2_update_lfo_with_modulation(x, 0);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo1polarity(t_ec2* x, long v) {
  x->lfo1_polarity = std::max(0L, std::min(2L, v));
  ec2_update_lfo_with_modulation(x, 0);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo1duty(t_ec2* x, double v) {
  x->lfo1_duty = std::max(0.0, std::min(1.0, v));
  ec2_update_lfo_with_modulation(x, 0);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// LFO 2
void ec2_lfo2shape(t_ec2* x, long v) {
  x->lfo2_shape = std::max(0L, std::min(4L, v));
  ec2_update_lfo_with_modulation(x, 1);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo2rate(t_ec2* x, double v) {
  x->lfo2_rate = std::max(0.001, std::min(100.0, v));
  ec2_update_lfo_with_modulation(x, 1);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo2polarity(t_ec2* x, long v) {
  x->lfo2_polarity = std::max(0L, std::min(2L, v));
  ec2_update_lfo_with_modulation(x, 1);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo2duty(t_ec2* x, double v) {
  x->lfo2_duty = std::max(0.0, std::min(1.0, v));
  ec2_update_lfo_with_modulation(x, 1);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// LFO 3
void ec2_lfo3shape(t_ec2* x, long v) {
  x->lfo3_shape = std::max(0L, std::min(4L, v));
  ec2_update_lfo_with_modulation(x, 2);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo3rate(t_ec2* x, double v) {
  x->lfo3_rate = std::max(0.001, std::min(100.0, v));
  ec2_update_lfo_with_modulation(x, 2);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo3polarity(t_ec2* x, long v) {
  x->lfo3_polarity = std::max(0L, std::min(2L, v));
  ec2_update_lfo_with_modulation(x, 2);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo3duty(t_ec2* x, double v) {
  x->lfo3_duty = std::max(0.0, std::min(1.0, v));
  ec2_update_lfo_with_modulation(x, 2);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// LFO 4
void ec2_lfo4shape(t_ec2* x, long v) {
  x->lfo4_shape = std::max(0L, std::min(4L, v));
  ec2_update_lfo_with_modulation(x, 3);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo4rate(t_ec2* x, double v) {
  x->lfo4_rate = std::max(0.001, std::min(100.0, v));
  ec2_update_lfo_with_modulation(x, 3);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo4polarity(t_ec2* x, long v) {
  x->lfo4_polarity = std::max(0L, std::min(2L, v));
  ec2_update_lfo_with_modulation(x, 3);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo4duty(t_ec2* x, double v) {
  x->lfo4_duty = std::max(0.0, std::min(1.0, v));
  ec2_update_lfo_with_modulation(x, 3);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// LFO 5
void ec2_lfo5shape(t_ec2* x, long v) {
  x->lfo5_shape = std::max(0L, std::min(4L, v));
  ec2_update_lfo_with_modulation(x, 4);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo5rate(t_ec2* x, double v) {
  x->lfo5_rate = std::max(0.001, std::min(100.0, v));
  ec2_update_lfo_with_modulation(x, 4);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo5polarity(t_ec2* x, long v) {
  x->lfo5_polarity = std::max(0L, std::min(2L, v));
  ec2_update_lfo_with_modulation(x, 4);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo5duty(t_ec2* x, double v) {
  x->lfo5_duty = std::max(0.0, std::min(1.0, v));
  ec2_update_lfo_with_modulation(x, 4);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// LFO 6
void ec2_lfo6shape(t_ec2* x, long v) {
  x->lfo6_shape = std::max(0L, std::min(4L, v));
  ec2_update_lfo_with_modulation(x, 5);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo6rate(t_ec2* x, double v) {
  x->lfo6_rate = std::max(0.001, std::min(100.0, v));
  ec2_update_lfo_with_modulation(x, 5);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo6polarity(t_ec2* x, long v) {
  x->lfo6_polarity = std::max(0L, std::min(2L, v));
  ec2_update_lfo_with_modulation(x, 5);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_lfo6duty(t_ec2* x, double v) {
  x->lfo6_duty = std::max(0.0, std::min(1.0, v));
  ec2_update_lfo_with_modulation(x, 5);
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

// ==================================================================
// LFO MODULATION SYSTEM - Helper Functions
// ==================================================================

// Find if a parameter is already assigned to an LFO destination
// Returns the LFO destination index within that LFO, or -1 if not found
int ec2_find_lfo_destination(t_ec2* x, int lfo_num, const std::string& param_name) {
  if (lfo_num < 1 || lfo_num > 6) return -1;

  LFOState& lfo = x->lfo_states[lfo_num - 1];
  for (size_t i = 0; i < lfo.destinations.size(); i++) {
    if (lfo.destinations[i].param_name == param_name) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

// Find which LFO (if any) is currently modulating a parameter
// Returns LFO number (1-6) or 0 if not modulated
int ec2_find_param_lfo_source(t_ec2* x, const std::string& param_name) {
  for (int lfo_num = 1; lfo_num <= 6; lfo_num++) {
    if (ec2_find_lfo_destination(x, lfo_num, param_name) >= 0) {
      return lfo_num;
    }
  }
  return 0;
}

// Get the effective modulation value for a parameter from its assigned LFO
// For deviation/spatial/LFO parameters (Max-level modulation)
// Returns modulation value in range based on LFO polarity
double ec2_get_lfo_modulation(t_ec2* x, const std::string& param_name) {
  int lfo_num = ec2_find_param_lfo_source(x, param_name);
  if (lfo_num == 0) return 0.0;

  int dest_idx = ec2_find_lfo_destination(x, lfo_num, param_name);
  if (dest_idx < 0) return 0.0;

  LFOState& lfo = x->lfo_states[lfo_num - 1];
  double depth = lfo.destinations[dest_idx].depth;

  // Get LFO current output from engine
  // Note: We approximate by reading LFO parameters since engine doesn't expose current value
  // For accurate modulation, the engine applies LFO internally
  // This function is used only for Max-level parameters (deviation, spatial, LFO-to-LFO)

  // Return depth (engine will multiply by actual LFO value at audio rate)
  return depth;
}

// Helper to get LFO routing info for engine params (lfoSource and depth)
// Sets lfoSource (0-6) and depth (0.0-1.0) for a parameter
void ec2_get_lfo_routing_for_engine(t_ec2* x, const std::string& param_name, int& lfo_source, double& depth) {
  int lfo_num = ec2_find_param_lfo_source(x, param_name);
  if (lfo_num == 0) {
    lfo_source = 0;
    depth = 0.0;
    return;
  }

  int dest_idx = ec2_find_lfo_destination(x, lfo_num, param_name);
  if (dest_idx < 0) {
    lfo_source = 0;
    depth = 0.0;
    return;
  }

  LFOState& lfo = x->lfo_states[lfo_num - 1];
  lfo_source = lfo_num;
  // Use parameter-specific depth directly (no global depth anymore)
  depth = lfo.destinations[dest_idx].depth;
}

// ==================================================================
// LFO MODULATION SYSTEM - Message Handlers
// ==================================================================

// Main message handler for LFO routing
// Handles: /lfo<N>_to_<param> <depth>
//   - depth > 0.0: connect/update LFO to parameter with given depth (0.0-1.0)
//   - depth = 0.0: disconnect LFO from parameter
//   - If parameter already controlled by different LFO, automatically disconnect from old LFO
//   - Maximum 8 parameters per LFO
void ec2_lfo_map(t_ec2* x, t_symbol* s, long argc, t_atom* argv) {
  std::string msg = s->s_name;

  // Ignore messages that don't start with "/lfo" (avoid catching unrelated "anything" messages)
  if (msg.find("/lfo") != 0) {
    return;  // Silently ignore - not an LFO message
  }

  // Check for /lfo<N>_to_<param> messages
  if (msg.find("/lfo") == 0 && msg.find("_to_") != std::string::npos) {
    // Extract LFO number and parameter name
    size_t lfo_start = 4;  // After "/lfo"
    size_t to_pos = msg.find("_to_");
    if (to_pos == std::string::npos) return;

    std::string lfo_num_str = msg.substr(lfo_start, to_pos - lfo_start);
    int lfo_num = std::atoi(lfo_num_str.c_str());

    if (lfo_num < 1 || lfo_num > 6) {
      object_error((t_object*)x, "invalid LFO number: %d (must be 1-6)", lfo_num);
      return;
    }

    std::string param_name = msg.substr(to_pos + 4);  // After "_to_"

    // "amp" is the parameter message name, but the engine routes it as "amplitude"
    if (param_name == "amp") param_name = "amplitude";

    // Require depth value
    if (argc < 1) {
      object_error((t_object*)x, "%s requires depth value (0.0-1.0)", msg.c_str());
      return;
    }

    double depth = atom_getfloat(argv);
    depth = std::max(0.0, std::min(1.0, depth));

    LFOState& lfo = x->lfo_states[lfo_num - 1];

    // depth = 0.0 means disconnect
    if (depth == 0.0) {
      // Find and remove this parameter from LFO destinations
      auto it = std::find_if(lfo.destinations.begin(), lfo.destinations.end(),
                             [&param_name](const LFODestination& d) { return d.param_name == param_name; });

      if (it != lfo.destinations.end()) {
        lfo.destinations.erase(it);
        post("ec2~: LFO%d disconnected from %s", lfo_num, param_name.c_str());
      }

      x->params_dirty = true;
      if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
      return;
    }

    // depth > 0.0 means connect/update

    // Check for LFO parameter modulation - LFOs cannot modulate any LFO parameters
    // (neither their own nor other LFOs - matches original EC2 behavior)
    if (param_name.find("lfo") == 0) {
      object_error((t_object*)x, "LFO parameters cannot be modulated by other LFOs (attempted: /lfo%d_to_%s)",
                   lfo_num, param_name.c_str());
      return;
    }

    // Block LFO routing to deviation parameters (_dev suffix)
    // Deviation parameters are NOT modulatable by LFOs
    if (param_name.length() > 4 && param_name.substr(param_name.length() - 4) == "_dev") {
      object_error((t_object*)x, "Deviation parameters cannot be modulated by LFOs (attempted: /lfo%d_to_%s)",
                   lfo_num, param_name.c_str());
      return;
    }

    // If this parameter is already controlled by a DIFFERENT LFO, remove it from that LFO
    // (a parameter can only be controlled by one LFO at a time - last message wins)
    for (int i = 0; i < 6; i++) {
      if (i == lfo_num - 1) continue;  // Skip current LFO

      auto& other_lfo = x->lfo_states[i];
      auto it = std::find_if(other_lfo.destinations.begin(), other_lfo.destinations.end(),
                             [&param_name](const LFODestination& d) { return d.param_name == param_name; });

      if (it != other_lfo.destinations.end()) {
        other_lfo.destinations.erase(it);
        post("ec2~: %s disconnected from LFO%d (now controlled by LFO%d)",
             param_name.c_str(), i + 1, lfo_num);
      }
    }

    // Check if this LFO already has this destination
    int dest_idx = ec2_find_lfo_destination(x, lfo_num, param_name);
    if (dest_idx >= 0) {
      // Already connected, just update depth silently
      lfo.destinations[dest_idx].depth = depth;
      x->params_dirty = true;
      if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
      return;
    }

    // Check for spatial allocation parameter coherence
    if (param_name == "fixedchan" && x->alloc_mode != 0) {
      object_warn((t_object*)x, "LFO%d connected to 'fixedchan', but allocmode is %ld (not Fixed Channel mode 0). This parameter has no effect.",
                 lfo_num, x->alloc_mode);
    } else if (param_name == "rrstep" && x->alloc_mode != 1) {
      object_warn((t_object*)x, "LFO%d connected to 'rrstep', but allocmode is %ld (not Round-Robin mode 1). This parameter has no effect.",
                 lfo_num, x->alloc_mode);
    } else if (param_name == "randspread" && x->alloc_mode != 2) {
      object_warn((t_object*)x, "LFO%d connected to 'randspread', but allocmode is %ld (not Random mode 2). This parameter has no effect.",
                 lfo_num, x->alloc_mode);
    } else if (param_name == "randspread_weighted" && x->alloc_mode != 3) {
      object_warn((t_object*)x, "LFO%d connected to 'randspread_weighted', but allocmode is %ld (not Weighted Random mode 3). This parameter has no effect.",
                 lfo_num, x->alloc_mode);
    } else if (param_name == "spatialcorr" && x->alloc_mode != 2) {
      object_warn((t_object*)x, "LFO%d connected to 'spatialcorr', but allocmode is %ld (not Random mode 2). This parameter has no effect.",
                 lfo_num, x->alloc_mode);
    } else if (param_name == "spatialcorr_weighted" && x->alloc_mode != 3) {
      object_warn((t_object*)x, "LFO%d connected to 'spatialcorr_weighted', but allocmode is %ld (not Weighted Random mode 3). This parameter has no effect.",
                 lfo_num, x->alloc_mode);
    } else if ((param_name == "pitchmin" || param_name == "pitchmax") && x->alloc_mode != 5) {
      object_warn((t_object*)x, "LFO%d connected to '%s', but allocmode is %ld (not Pitch-to-Space mode 5). This parameter has no effect.",
                 lfo_num, param_name.c_str(), x->alloc_mode);
    } else if ((param_name == "distfreqmin" || param_name == "distfreqmax") && x->alloc_mode != 7) {
      object_warn((t_object*)x, "LFO%d connected to '%s', but allocmode is %ld (not Distance mode 7). This parameter has no effect.",
                 lfo_num, param_name.c_str(), x->alloc_mode);
    } else if ((param_name == "trajshape" || param_name == "trajrate" || param_name == "trajdepth") &&
               x->alloc_mode != 6) {
      object_warn((t_object*)x, "LFO%d connected to '%s', but allocmode is %ld (not Trajectory mode 6). This parameter has no effect.",
                 lfo_num, param_name.c_str(), x->alloc_mode);
    }

    // Add new destination
    lfo.destinations.push_back(LFODestination(param_name, depth));
    post("ec2~: LFO%d connected to %s (depth %.3f)", lfo_num, param_name.c_str(), depth);

    x->params_dirty = true;
    if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
    return;
  }
}

// ==================================================================
// SPATIAL ALLOCATION PARAMETERS (9 total - real-time messages)
// ==================================================================

// Attribute setter: without it a runtime change of allocmode would not mark
// the parameters dirty and would reach the engine only with the next message
t_max_err ec2_allocmode_setter(t_ec2* x, void* attr, long argc, t_atom* argv) {
  if (!x || !x->engine) return MAX_ERR_NONE;

  if (argc && argv) {
    x->alloc_mode = std::max(0L, std::min(7L, static_cast<long>(atom_getlong(argv))));
    x->params_dirty = true;
    // osc_outlet does not exist yet while attributes are processed in ec2_new
    if (!x->suppress_osc_output && x->osc_outlet) ec2_send_osc_bundle(x);
    ec2_refresh_param_window(x);
  }
  return MAX_ERR_NONE;
}

void ec2_fixedchan(t_ec2* x, long v) {
  x->fixed_channel = std::max(1L, std::min(16L, v));  // User-facing: 1-16
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_rrstep(t_ec2* x, long v) {
  x->rr_step = std::max(1L, std::min(16L, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_randspread(t_ec2* x, double v) {
  x->random_spread = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_randspread_weighted(t_ec2* x, double v) {
  x->random_spread_weighted = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_spatialcorr(t_ec2* x, double v) {
  x->spatial_corr = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_spatialcorr_weighted(t_ec2* x, double v) {
  x->spatial_corr_weighted = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_pitchmin(t_ec2* x, double v) {
  x->pitch_min = std::max(20.0, std::min(20000.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_pitchmax(t_ec2* x, double v) {
  x->pitch_max = std::max(20.0, std::min(20000.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_distfreqmin(t_ec2* x, double v) {
  x->dist_freq_min = std::max(20.0, std::min(20000.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_distfreqmax(t_ec2* x, double v) {
  x->dist_freq_max = std::max(20.0, std::min(20000.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_trajshape(t_ec2* x, long v) {
  x->traj_shape = std::max(0L, std::min(5L, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_trajrate(t_ec2* x, double v) {
  x->traj_rate = std::max(0.001, std::min(100.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_trajdepth(t_ec2* x, double v) {
  x->traj_depth = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_spiral_factor(t_ec2* x, double v) {
  x->spiral_factor = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_pendulum_decay(t_ec2* x, double v) {
  x->pendulum_decay = std::max(0.0, std::min(1.0, v));
  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
  ec2_refresh_param_window(x);
}

void ec2_weights(t_ec2* x, t_symbol* s, long argc, t_atom* argv) {
  x->channel_weights->clear();

  if (argc == 0) {
    x->params_dirty = true;  // Empty list resets to uniform weights
    if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
    return;
  }

  double sum = 0.0;
  for (long i = 0; i < argc; i++) {
    double weight = atom_getfloat(argv + i);
    if (weight < 0.0) weight = 0.0;
    x->channel_weights->push_back(weight);
    sum += weight;
  }

  if (sum > 0.0) {
    for (size_t i = 0; i < x->channel_weights->size(); i++) {
      (*x->channel_weights)[i] /= sum;
    }
  } else {
    x->channel_weights->clear();  // All-zero list: fall back to uniform weights
  }

  x->params_dirty = true;
  if (!x->suppress_osc_output) ec2_send_osc_bundle(x);
}

// ==================================================================
// BUFFER MANAGEMENT
// ==================================================================

t_max_err ec2_buffer_setter(t_ec2* x, void* attr, long argc, t_atom* argv) {
  if (!x || !x->engine) return MAX_ERR_NONE;

  if (argc && argv) {
    t_symbol* s = atom_getsym(argv);
    if (s && s != gensym("")) {
      x->buffer_name = s;

      // Free old buffer_ref if exists
      if (x->buffer_ref) {
        object_free(x->buffer_ref);
      }

      // Create buffer_ref to monitor buffer~ changes
      x->buffer_ref = buffer_ref_new((t_object*)x, s);

      auto audio_buf = ec2_buffer_helper::loadFromMaxBuffer(s->s_name);
      if (audio_buf) {
        x->engine->setAudioBuffer(audio_buf, 0);
      }
    }
  }
  return MAX_ERR_NONE;
}

void ec2_buffer(t_ec2* x, t_symbol* s) {
  if (!x || !x->engine) return;

  if (!s || s == gensym("")) {
    if (x->buffer_ref) {
      object_free(x->buffer_ref);
      x->buffer_ref = nullptr;
    }
    x->engine->setAudioBuffer(nullptr, 0);
    return;
  }

  x->buffer_name = s;

  // Free old buffer_ref if exists
  if (x->buffer_ref) {
    object_free(x->buffer_ref);
  }

  // Create buffer_ref to monitor buffer~ changes
  x->buffer_ref = buffer_ref_new((t_object*)x, s);

  auto audio_buf = ec2_buffer_helper::loadFromMaxBuffer(s->s_name);
  if (audio_buf) {
    post("ec2_buffer: loaded buffer '%s', size=%d, frames=%d, channels=%d",
         s->s_name, audio_buf->size, audio_buf->frames, audio_buf->channels);
    x->engine->setAudioBuffer(audio_buf, 0);
  } else {
    post("ec2_buffer: buffer '%s' not found yet (will load when available)", s->s_name);
  }
}

// ==================================================================
// FULLPACKET HANDLER (OSC from udpreceive)
// ==================================================================

void ec2_fullpacket(t_ec2* x, t_symbol* s, long argc, t_atom* argv) {
  if (argc < 2) return;

  long bundle_size = atom_getlong(&argv[0]);
  long bundle_ptr_val = atom_getlong(&argv[1]);

  if (bundle_ptr_val == 0 || bundle_size <= 0 || bundle_size >= 1048576) {
    return;
  }

  char* data = (char*)bundle_ptr_val;
  if (!data) return;

  // Check for #bundle header
  if (bundle_size < 8 || memcmp(data, "#bundle", 8) != 0) {
    return;
  }

  // CRITICAL: Copy immediately (udpreceive will free the buffer)
  x->input_buffer->resize(bundle_size);
  std::memcpy(x->input_buffer->data(), data, bundle_size);

  // Parse and update
  x->suppress_osc_output = true;
  ec2_parse_osc_bundle(x, x->input_buffer->data(), bundle_size);
  x->suppress_osc_output = false;

  // Individual handlers already set params_dirty = true
  ec2_send_osc_bundle(x);
}

// ==================================================================
// OSC MESSAGE HANDLER
// ==================================================================

void ec2_osc_handler(t_ec2* x, t_symbol* s, long argc, t_atom* argv) {
  // Handle OSC-style messages like "/grainrate 50"
  if (s && s->s_name[0] == '/') {
    std::string msg = s->s_name;

    // Route LFO modulation messages: /lfo<N>_to_<param> <depth>
    if (msg.find("/lfo") == 0 && msg.find("_to_") != std::string::npos) {
      ec2_lfo_map(x, s, argc, argv);
      return;
    }

    // Weights list: /weights w1 w2 ... (same handler as the "weights" message)
    if (msg == "/weights") {
      ec2_weights(x, s, argc, argv);
      return;
    }

    // Standard parameter messages
    std::string param_name = msg.substr(1);  // Skip '/'
    if (argc > 0) {
      double value = atom_getfloat(&argv[0]);
      ec2_handle_osc_parameter(x, param_name, value);
    }
  } else if (s && argc > 0) {
    // Parameter names without slash and without a dedicated method (e.g. "lfo1rate 2",
    // as sent by the parameter window): same routing as the OSC form.
    // Unknown names are ignored by ec2_handle_osc_parameter.
    ec2_handle_osc_parameter(x, s->s_name, atom_getfloat(&argv[0]));
  }
}

// ==================================================================
// HELPER FUNCTIONS
// ==================================================================

// ec2_update_engine_params — single authoritative copy point
//
// Parameters live in TWO places: t_ec2 (Max attribute system, message-thread
// owner) and ec2::SynthParameters (engine, read on the audio thread).
// This function is the ONLY place where they are synchronised.
//
// CHECKLIST when adding a new parameter:
//   1. Add field to t_ec2 struct (ec2_tilde.cpp, struct _ec2)
//   2. Add field to SynthParameters (ec2_engine.h)
//   3. Register a message/attribute handler (ext_main)
//   4. Copy t_ec2 field → SynthParameters here
//   5. Initialise the t_ec2 field in ec2_new
//
void ec2_update_engine_params(t_ec2* x) {
  ec2::SynthParameters params;

  // Basic synthesis
  params.grainRate = x->grain_rate;
  params.async = x->async;
  params.intermittency = x->intermittency;
  params.streams = (int)x->streams;
  params.playbackRate = x->playback_rate;
  params.grainDuration = x->grain_duration;
  params.envelope = x->envelope_shape;

  // Amplitude in dB (EC2 original: -180 to 48 dB)
  params.amplitude = x->amplitude;

  // Filtering
  params.filterFreq = x->filter_freq;
  params.resonance = x->resonance;

  // Spatial
  params.pan = x->stereo_pan;
  params.scanBegin = x->scan_start;
  params.scanRange = x->scan_range;
  params.scanSpeed = x->scan_speed;

  // Sound file selection (for polybuffer~ support)
  params.soundFile = static_cast<int>(x->sound_file);

  // Deviations (direct values - NOT modulatable by LFOs)
  params.grainRateDeviation = x->grain_rate_dev;
  params.asyncDeviation = x->async_dev;
  params.intermittencyDeviation = x->intermittency_dev;
  params.streamsDeviation = x->streams_dev;
  params.playbackDeviation = x->playback_dev;
  params.durationDeviation = x->duration_dev;
  params.envelopeDeviation = x->envelope_dev;
  params.panDeviation = x->pan_dev;
  params.amplitudeDeviation = x->amp_dev;
  params.filterFreqDeviation = x->filterfreq_dev;
  params.resonanceDeviation = x->resonance_dev;
  params.scanBeginDeviation = x->scanstart_dev;
  params.scanRangeDeviation = x->scanrange_dev;
  params.scanSpeedDeviation = x->scanspeed_dev;

  // Spatial allocation (with LFO modulation applied)
  params.spatial.mode = static_cast<ec2::AllocationMode>(x->alloc_mode);
  params.spatial.numChannels = x->outputs;  // CRITICAL: Set number of output channels!

  // Restrict allocation to the channels that actually exist
  // (SpatialParameters' default channel list covers all MAX_AUDIO_OUTS channels)
  params.spatial.channelList.resize(x->outputs);
  for (int i = 0; i < x->outputs; ++i) {
    params.spatial.channelList[i] = i;
  }

  // Apply LFO modulation to spatial parameters
  // For int params: modulated_value = base_value + (int)(lfo_mod * range)
  // For float params: modulated_value = base_value * (1.0 + lfo_mod)
  double fixedchan_mod = ec2_get_lfo_modulation(x, "fixedchan");
  double rrstep_mod = ec2_get_lfo_modulation(x, "rrstep");
  double randspread_mod = ec2_get_lfo_modulation(x, "randspread");
  double randspread_weighted_mod = ec2_get_lfo_modulation(x, "randspread_weighted");
  double spatialcorr_mod = ec2_get_lfo_modulation(x, "spatialcorr");
  double spatialcorr_weighted_mod = ec2_get_lfo_modulation(x, "spatialcorr_weighted");
  double pitchmin_mod = ec2_get_lfo_modulation(x, "pitchmin");
  double pitchmax_mod = ec2_get_lfo_modulation(x, "pitchmax");
  double distfreqmin_mod = ec2_get_lfo_modulation(x, "distfreqmin");
  double distfreqmax_mod = ec2_get_lfo_modulation(x, "distfreqmax");
  double trajshape_mod = ec2_get_lfo_modulation(x, "trajshape");
  double trajrate_mod = ec2_get_lfo_modulation(x, "trajrate");
  double trajdepth_mod = ec2_get_lfo_modulation(x, "trajdepth");

  // Convert from 1-based (user-facing) to 0-based (engine internal)
  // Clamp to the last existing channel (fixedchan > @outputs would otherwise be silent)
  params.spatial.fixedChannel = (x->fixed_channel - 1) + static_cast<int>(fixedchan_mod * x->outputs);
  params.spatial.fixedChannel = std::max(0, std::min(static_cast<int>(x->outputs) - 1,
                                                     params.spatial.fixedChannel));
  params.spatial.roundRobinStep = x->rr_step + static_cast<int>(rrstep_mod * 16);

  // Select spread based on allocation mode: mode 2 uses randspread, mode 3 uses randspread_weighted
  if (x->alloc_mode == 2) {
    // Random mode: use randspread
    params.spatial.spread = x->random_spread * (1.0 + randspread_mod);
  } else if (x->alloc_mode == 3) {
    // Weighted mode: use randspread_weighted
    params.spatial.spread = x->random_spread_weighted * (1.0 + randspread_weighted_mod);
  } else {
    // Other modes: default to 0 (no spread)
    params.spatial.spread = 0.0;
  }

  // Select spatialCorr based on allocation mode: mode 2 uses spatialcorr, mode 3 uses spatialcorr_weighted
  if (x->alloc_mode == 2) {
    // Random mode: use spatialcorr
    params.spatial.spatialCorr = x->spatial_corr * (1.0 + spatialcorr_mod);
  } else if (x->alloc_mode == 3) {
    // Weighted mode: use spatialcorr_weighted
    params.spatial.spatialCorr = x->spatial_corr_weighted * (1.0 + spatialcorr_weighted_mod);
  } else {
    // Other modes: default to 0 (no spatial correlation)
    params.spatial.spatialCorr = 0.0;
  }

  params.spatial.pitchMin = x->pitch_min * (1.0 + pitchmin_mod);
  params.spatial.pitchMax = x->pitch_max * (1.0 + pitchmax_mod);
  params.spatial.distFreqMin = x->dist_freq_min * (1.0 + distfreqmin_mod);
  params.spatial.distFreqMax = x->dist_freq_max * (1.0 + distfreqmax_mod);
  params.spatial.trajShape = static_cast<ec2::TrajectoryShape>(x->traj_shape + static_cast<int>(trajshape_mod * 6));
  params.spatial.trajRate = x->traj_rate * (1.0 + trajrate_mod);
  params.spatial.trajDepth = x->traj_depth * (1.0 + trajdepth_mod);
  params.spatial.spiralFactor = x->spiral_factor;
  params.spatial.pendulumDecay = x->pendulum_decay;

  // Weighted mode: transfer channel weights if specified
  // Channels not named in the list get weight 0 (not the uniform default)
  if (!x->channel_weights->empty()) {
    for (size_t i = 0; i < params.spatial.weights.size(); i++) {
      params.spatial.weights[i] = (i < x->channel_weights->size()) ? (*x->channel_weights)[i] : 0.0f;
    }
  }

  // Modulation routing (14 parameters - using new LFO routing system)
  // Use temporary doubles for conversion from helper function, then assign to float members
  double temp_depth;

  ec2_get_lfo_routing_for_engine(x, "grainrate", params.modGrainRate.lfoSource, temp_depth);
  params.modGrainRate.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "async", params.modAsync.lfoSource, temp_depth);
  params.modAsync.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "intermittency", params.modIntermittency.lfoSource, temp_depth);
  params.modIntermittency.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "streams", params.modStreams.lfoSource, temp_depth);
  params.modStreams.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "playback", params.modPlaybackRate.lfoSource, temp_depth);
  params.modPlaybackRate.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "duration", params.modGrainDuration.lfoSource, temp_depth);
  params.modGrainDuration.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "envelope", params.modEnvelope.lfoSource, temp_depth);
  params.modEnvelope.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "filterfreq", params.modFilterFreq.lfoSource, temp_depth);
  params.modFilterFreq.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "resonance", params.modResonance.lfoSource, temp_depth);
  params.modResonance.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "pan", params.modPan.lfoSource, temp_depth);
  params.modPan.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "amplitude", params.modAmplitude.lfoSource, temp_depth);
  params.modAmplitude.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "scanstart", params.modScanBegin.lfoSource, temp_depth);
  params.modScanBegin.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "scanrange", params.modScanRange.lfoSource, temp_depth);
  params.modScanRange.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "scanspeed", params.modScanSpeed.lfoSource, temp_depth);
  params.modScanSpeed.depth = static_cast<float>(temp_depth);

  ec2_get_lfo_routing_for_engine(x, "soundfile", params.modSoundFile.lfoSource, temp_depth);
  params.modSoundFile.depth = static_cast<float>(temp_depth);

  x->engine->updateParameters(params);
}

void ec2_send_osc_bundle(t_ec2* x) {
  // Check suppress flag
  if (x->suppress_osc_output) return;

  // Build OSC bundle with grain visualization data (not parameters anymore)
  // Parameters are now displayed in the native UI window opened with double-click
  x->osc_bundle_buffer->clear();

  // OSC bundle header: "#bundle\0" (8 bytes)
  const char* bundle_header = "#bundle";
  for (int i = 0; i < 8; i++) {
    x->osc_bundle_buffer->push_back(i < 7 ? bundle_header[i] : 0);
  }

  // Timetag (8 bytes) - immediate (0x0000000000000001)
  for (int i = 0; i < 7; i++) x->osc_bundle_buffer->push_back(0);
  x->osc_bundle_buffer->push_back(1);

  // Helper lambda to add OSC message to bundle
  // Stores values as double with ',d' type tag for compatibility
  auto add_message = [&](std::vector<unsigned char>& vec, const std::string& addr, float value) {
    size_t start_pos = vec.size();

    // Add size placeholder (4 zero bytes) - will be back-filled later
    vec.push_back(0);
    vec.push_back(0);
    vec.push_back(0);
    vec.push_back(0);

    // Add "/" + address string
    std::string full_addr = std::string("/") + addr;
    for (char c : full_addr) {
      vec.push_back(static_cast<unsigned char>(c));
    }
    vec.push_back(0); // null terminator

    // Pad to 4-byte boundary
    while (vec.size() % 4 != 0) {
      vec.push_back(0);
    }

    // Type tag string ",d\0\0" (4 bytes) - DOUBLE type tag
    vec.push_back(',');
    vec.push_back('d'); // 'd' for double (8 bytes)
    vec.push_back(0);
    vec.push_back(0);

    // Convert float to double, then store as 8-byte big-endian double
    double dval = static_cast<double>(value);
    union { double d; uint64_t i; } u;
    u.d = dval;

    // Store as big-endian (network byte order)
    uint64_t val = u.i;
    vec.push_back(static_cast<unsigned char>((val >> 56) & 0xFF));
    vec.push_back(static_cast<unsigned char>((val >> 48) & 0xFF));
    vec.push_back(static_cast<unsigned char>((val >> 40) & 0xFF));
    vec.push_back(static_cast<unsigned char>((val >> 32) & 0xFF));
    vec.push_back(static_cast<unsigned char>((val >> 24) & 0xFF));
    vec.push_back(static_cast<unsigned char>((val >> 16) & 0xFF));
    vec.push_back(static_cast<unsigned char>((val >> 8) & 0xFF));
    vec.push_back(static_cast<unsigned char>(val & 0xFF));

    // Back-fill message size (excluding the 4-byte size field itself)
    uint32_t msg_size = static_cast<uint32_t>(vec.size() - start_pos - 4);
    // Store as big-endian (network byte order) - MSB first
    vec[start_pos + 0] = static_cast<unsigned char>((msg_size >> 24) & 0xFF);
    vec[start_pos + 1] = static_cast<unsigned char>((msg_size >> 16) & 0xFF);
    vec[start_pos + 2] = static_cast<unsigned char>((msg_size >> 8) & 0xFF);
    vec[start_pos + 3] = static_cast<unsigned char>(msg_size & 0xFF);
  };

  // Helper lambda to add OSC message with float list
  auto add_message_list = [&](std::vector<unsigned char>& vec, const std::string& addr,
                              const std::vector<float>& values) {
    if (values.empty()) return;

    size_t start_pos = vec.size();

    // Add size placeholder (4 zero bytes)
    vec.push_back(0); vec.push_back(0); vec.push_back(0); vec.push_back(0);

    // Add "/" + address string
    std::string full_addr = std::string("/") + addr;
    for (char c : full_addr) {
      vec.push_back(static_cast<unsigned char>(c));
    }
    vec.push_back(0);

    // Pad to 4-byte boundary
    while (vec.size() % 4 != 0) vec.push_back(0);

    // Type tag string: "," + N 'd' chars + null padding
    vec.push_back(',');
    for (size_t i = 0; i < values.size(); ++i) {
      vec.push_back('d');
    }
    vec.push_back(0);
    while (vec.size() % 4 != 0) vec.push_back(0);

    // Add each value as big-endian double
    for (float val : values) {
      double dval = static_cast<double>(val);
      union { double d; uint64_t i; } u;
      u.d = dval;
      uint64_t v = u.i;
      vec.push_back(static_cast<unsigned char>((v >> 56) & 0xFF));
      vec.push_back(static_cast<unsigned char>((v >> 48) & 0xFF));
      vec.push_back(static_cast<unsigned char>((v >> 40) & 0xFF));
      vec.push_back(static_cast<unsigned char>((v >> 32) & 0xFF));
      vec.push_back(static_cast<unsigned char>((v >> 24) & 0xFF));
      vec.push_back(static_cast<unsigned char>((v >> 16) & 0xFF));
      vec.push_back(static_cast<unsigned char>((v >> 8) & 0xFF));
      vec.push_back(static_cast<unsigned char>(v & 0xFF));
    }

    // Back-fill message size
    uint32_t msg_size = static_cast<uint32_t>(vec.size() - start_pos - 4);
    vec[start_pos + 0] = static_cast<unsigned char>((msg_size >> 24) & 0xFF);
    vec[start_pos + 1] = static_cast<unsigned char>((msg_size >> 16) & 0xFF);
    vec[start_pos + 2] = static_cast<unsigned char>((msg_size >> 8) & 0xFF);
    vec[start_pos + 3] = static_cast<unsigned char>(msg_size & 0xFF);
  };

  // ==================================================================
  // GRAIN VISUALIZATION OUTPUT (for waveform~ display)
  // ==================================================================

  // 1. Active grain count
  int grain_count = x->engine ? x->engine->getActiveVoiceCount() : 0;
  add_message(*x->osc_bundle_buffer, "grain_count", static_cast<float>(grain_count));

  // 2. Scan window (theoretical region) - normalized 0-1
  float grain_start = x->scan_start;
  float grain_end = x->scan_start + x->scan_range;

  // Handle negative scan range (reverse scanning)
  if (x->scan_range < 0.0f) {
    grain_end = x->scan_start;
    grain_start = x->scan_start + x->scan_range;
  }

  // Clamp to valid range
  grain_start = std::max(0.0f, std::min(1.0f, grain_start));
  grain_end = std::max(0.0f, std::min(1.0f, grain_end));

  add_message(*x->osc_bundle_buffer, "grain_start", grain_start);
  add_message(*x->osc_bundle_buffer, "grain_end", grain_end);

  // 3. Current scan position (playhead) - normalized 0-1
  float scan_position = x->engine ? x->engine->getScanPosition() : 0.0f;
  add_message(*x->osc_bundle_buffer, "scan_position", scan_position);

  // 4. Individual grain positions (fixed size = @max_count)
  // Format: /grain_positions <pos1> <pos2> ... <posN>
  // Where N = @max_count, and each pos is 0.0-1.0 (active) or -1 (empty slot)
  // 5. Grain bounds (actual min/max of active grains)
  float min_pos = 0.0f, max_pos = 0.0f;

  if (x->engine) {
    std::vector<float> active_positions;
    x->engine->getGrainPositions(active_positions, static_cast<int>(x->grain_vis_count), min_pos, max_pos);

    // Build fixed-size position list with -1 for empty slots (no count prefix)
    std::vector<float> positions_output;

    for (int i = 0; i < x->grain_vis_count; ++i) {
      if (i < static_cast<int>(active_positions.size())) {
        positions_output.push_back(active_positions[i]);
      } else {
        positions_output.push_back(-1.0f);  // Empty slot
      }
    }

    add_message_list(*x->osc_bundle_buffer, "grain_positions", positions_output);
  } else {
    // No engine - output empty list with all -1
    std::vector<float> positions_output;
    for (int i = 0; i < x->grain_vis_count; ++i) {
      positions_output.push_back(-1.0f);
    }
    add_message_list(*x->osc_bundle_buffer, "grain_positions", positions_output);
  }

  // Output grain bounds
  add_message(*x->osc_bundle_buffer, "grain_min_pos", min_pos);
  add_message(*x->osc_bundle_buffer, "grain_max_pos", max_pos);

  // Output as FullPacket (size + pointer)
  t_atom out_atoms[2];
  long bundle_size = x->osc_bundle_buffer->size();
  unsigned char* bundle_ptr = x->osc_bundle_buffer->data();


  atom_setlong(&out_atoms[0], bundle_size);
  atom_setlong(&out_atoms[1], (t_atom_long)bundle_ptr);
  outlet_anything(x->osc_outlet, gensym("FullPacket"), 2, out_atoms);
}

void ec2_parse_osc_bundle(t_ec2* x, const unsigned char* data, size_t size) {
  if (size < 16) return;  // Minimum bundle size: 8 (header) + 8 (timetag)

  // Verify bundle header "#bundle\0"
  if (memcmp(data, "#bundle", 8) != 0) return;

  size_t pos = 16;  // Skip header (8) + timetag (8)

  // Parse all messages in bundle
  while (pos + 4 <= size) {
    // Read message size (big-endian)
    uint32_t msg_size = (data[pos] << 24) | (data[pos+1] << 16) |
                        (data[pos+2] << 8) | data[pos+3];
    pos += 4;

    if (pos + msg_size > size) break;

    // Parse this message
    ec2_parse_osc_message(x, data + pos, msg_size);

    pos += msg_size;
  }
}

void ec2_parse_osc_message(t_ec2* x, const unsigned char* data, size_t size) {
  if (size < 4) return;

  // Extract OSC address (null-terminated string)
  std::string address;
  size_t pos = 0;
  while (pos < size && data[pos] != 0) {
    address += data[pos++];
  }
  if (pos >= size) return;

  // Skip to 4-byte boundary after address
  pos = (pos + 4) & ~3;
  if (pos >= size) return;

  // Extract type tag string (starts with ',')
  if (data[pos] != ',') return;
  pos++;

  char type_tag = (pos < size) ? data[pos] : 0;
  pos++;

  // Skip to 4-byte boundary after type tags
  pos = (pos + 3) & ~3;
  if (pos >= size) return;

  // Parse value based on type tag
  double value = 0.0;
  if (type_tag == 'f') {
    // Float (4 bytes, big-endian)
    if (pos + 4 > size) return;
    uint32_t raw = (data[pos] << 24) | (data[pos+1] << 16) |
                   (data[pos+2] << 8) | data[pos+3];
    float fval;
    memcpy(&fval, &raw, 4);
    value = fval;
  } else if (type_tag == 'd') {
    // Double (8 bytes, big-endian)
    if (pos + 8 > size) return;
    uint64_t raw = ((uint64_t)data[pos] << 56) | ((uint64_t)data[pos+1] << 48) |
                   ((uint64_t)data[pos+2] << 40) | ((uint64_t)data[pos+3] << 32) |
                   ((uint64_t)data[pos+4] << 24) | ((uint64_t)data[pos+5] << 16) |
                   ((uint64_t)data[pos+6] << 8) | (uint64_t)data[pos+7];
    memcpy(&value, &raw, 8);
  } else if (type_tag == 'i') {
    // Integer (4 bytes, big-endian)
    if (pos + 4 > size) return;
    int32_t ival = (data[pos] << 24) | (data[pos+1] << 16) |
                   (data[pos+2] << 8) | data[pos+3];
    value = ival;
  }

  // Remove leading '/' from address if present
  std::string param_name = address;
  if (!param_name.empty() && param_name[0] == '/') {
    param_name = param_name.substr(1);
  }

  // Route to parameter handler
  ec2_handle_osc_parameter(x, param_name, value);
}

void ec2_handle_osc_parameter(t_ec2* x, const std::string& param_name, double value) {
  // Route OSC parameter to appropriate handler
  if (param_name == "grainrate") ec2_grainrate(x, value);
  else if (param_name == "async") ec2_async(x, value);
  else if (param_name == "intermittency") ec2_intermittency(x, value);
  else if (param_name == "streams") ec2_streams(x, value);
  else if (param_name == "playback") ec2_playback(x, value);
  else if (param_name == "duration") ec2_duration(x, value);
  else if (param_name == "envelope") ec2_envelope(x, value);
  else if (param_name == "amplitude" || param_name == "amp") ec2_amplitude(x, value);
  else if (param_name == "filterfreq") ec2_filterfreq(x, value);
  else if (param_name == "resonance") ec2_resonance(x, value);
  else if (param_name == "pan") ec2_pan(x, value);
  else if (param_name == "scanstart") ec2_scanstart(x, value);
  else if (param_name == "scanrange") ec2_scanrange(x, value);
  else if (param_name == "scanspeed") ec2_scanspeed(x, value);
  // Sound file selection
  else if (param_name == "soundfile") ec2_soundfile(x, static_cast<long>(value));
  // Deviations
  else if (param_name == "grainrate_dev") ec2_grainrate_dev(x, value);
  else if (param_name == "async_dev") ec2_async_dev(x, value);
  else if (param_name == "intermittency_dev") ec2_intermittency_dev(x, value);
  else if (param_name == "streams_dev") ec2_streams_dev(x, value);
  else if (param_name == "playback_dev") ec2_playback_dev(x, value);
  else if (param_name == "duration_dev") ec2_duration_dev(x, value);
  else if (param_name == "envelope_dev") ec2_envelope_dev(x, value);
  else if (param_name == "pan_dev") ec2_pan_dev(x, value);
  else if (param_name == "amp_dev") ec2_amp_dev(x, value);
  else if (param_name == "filterfreq_dev") ec2_filterfreq_dev(x, value);
  else if (param_name == "resonance_dev") ec2_resonance_dev(x, value);
  else if (param_name == "scanstart_dev") ec2_scanstart_dev(x, value);
  else if (param_name == "scanrange_dev") ec2_scanrange_dev(x, value);
  else if (param_name == "scanspeed_dev") ec2_scanspeed_dev(x, value);
  // LFOs
  else if (param_name == "lfo1shape") ec2_lfo1shape(x, value);
  else if (param_name == "lfo1rate") ec2_lfo1rate(x, value);
  else if (param_name == "lfo1polarity") ec2_lfo1polarity(x, value);
  else if (param_name == "lfo1duty") ec2_lfo1duty(x, value);
  else if (param_name == "lfo2shape") ec2_lfo2shape(x, value);
  else if (param_name == "lfo2rate") ec2_lfo2rate(x, value);
  else if (param_name == "lfo2polarity") ec2_lfo2polarity(x, value);
  else if (param_name == "lfo2duty") ec2_lfo2duty(x, value);
  else if (param_name == "lfo3shape") ec2_lfo3shape(x, value);
  else if (param_name == "lfo3rate") ec2_lfo3rate(x, value);
  else if (param_name == "lfo3polarity") ec2_lfo3polarity(x, value);
  else if (param_name == "lfo3duty") ec2_lfo3duty(x, value);
  else if (param_name == "lfo4shape") ec2_lfo4shape(x, value);
  else if (param_name == "lfo4rate") ec2_lfo4rate(x, value);
  else if (param_name == "lfo4polarity") ec2_lfo4polarity(x, value);
  else if (param_name == "lfo4duty") ec2_lfo4duty(x, value);
  else if (param_name == "lfo5shape") ec2_lfo5shape(x, value);
  else if (param_name == "lfo5rate") ec2_lfo5rate(x, value);
  else if (param_name == "lfo5polarity") ec2_lfo5polarity(x, value);
  else if (param_name == "lfo5duty") ec2_lfo5duty(x, value);
  else if (param_name == "lfo6shape") ec2_lfo6shape(x, value);
  else if (param_name == "lfo6rate") ec2_lfo6rate(x, value);
  else if (param_name == "lfo6polarity") ec2_lfo6polarity(x, value);
  else if (param_name == "lfo6duty") ec2_lfo6duty(x, value);
  // NOTE: LFO modulation routing is now handled by ec2_lfo_map() via "anything" messages
  // Spatial allocation parameters
  else if (param_name == "fixedchan") ec2_fixedchan(x, (long)value);
  else if (param_name == "rrstep") ec2_rrstep(x, (long)value);
  else if (param_name == "randspread") ec2_randspread(x, value);
  else if (param_name == "randspread_weighted") ec2_randspread_weighted(x, value);
  else if (param_name == "spatialcorr") ec2_spatialcorr(x, value);
  else if (param_name == "spatialcorr_weighted") ec2_spatialcorr_weighted(x, value);
  else if (param_name == "pitchmin") ec2_pitchmin(x, value);
  else if (param_name == "pitchmax") ec2_pitchmax(x, value);
  else if (param_name == "distfreqmin") ec2_distfreqmin(x, value);
  else if (param_name == "distfreqmax") ec2_distfreqmax(x, value);
  else if (param_name == "trajshape") ec2_trajshape(x, (long)value);
  else if (param_name == "trajrate") ec2_trajrate(x, value);
  else if (param_name == "trajdepth") ec2_trajdepth(x, value);
  else if (param_name == "spiral_factor") ec2_spiral_factor(x, value);
  else if (param_name == "pendulum_decay") ec2_pendulum_decay(x, value);
  // NOTE: weights parameter requires list parsing, handled separately in FullPacket parsing
}
