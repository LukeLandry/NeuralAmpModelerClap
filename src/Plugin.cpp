#include "Plugin.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <clap/ext/audio-ports.h>
#include <clap/ext/state.h>
#include <clap/process.h>

#include <NAM/dsp.h>
#include <NAM/get_dsp.h>

namespace nam_clap
{

namespace
{

constexpr const char* kPluginId = "com.lukelandry.neuralampmodelerclap";
constexpr std::array<const char*, 3> kFeatures = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_STEREO,
                                                  nullptr};
constexpr std::array<char, 8> kStateMagic = {'N', 'A', 'M', 'C', 'L', 'A', 'P', '1'};

const clap_plugin_descriptor_t kDescriptor = {
  CLAP_VERSION_INIT,
  kPluginId,
  "NeuralAmpModelerClap",
  "Luke Landry",
  "",
  "",
  "",
  "0.1.0",
  "Minimal CLAP wrapper for NeuralAmpModelerCore",
  kFeatures.data(),
};

bool write_all(const clap_ostream_t* stream, const void* data, uint64_t size)
{
  const auto* bytes = static_cast<const std::byte*>(data);
  uint64_t written = 0;
  while (written < size)
  {
    const int64_t result = stream->write(stream, bytes + written, size - written);
    if (result <= 0)
      return false;
    written += static_cast<uint64_t>(result);
  }
  return true;
}

bool read_all(const clap_istream_t* stream, void* data, uint64_t size)
{
  auto* bytes = static_cast<std::byte*>(data);
  uint64_t read = 0;
  while (read < size)
  {
    const int64_t result = stream->read(stream, bytes + read, size - read);
    if (result <= 0)
      return false;
    read += static_cast<uint64_t>(result);
  }
  return true;
}

void copy_stereo_passthrough(const clap_process_t* process)
{
  if (process->audio_inputs_count == 0 || process->audio_outputs_count == 0)
    return;

  const clap_audio_buffer_t& input = process->audio_inputs[0];
  clap_audio_buffer_t& output = process->audio_outputs[0];
  if (!input.data32 || !output.data32)
    return;

  const uint32_t channels = std::min({input.channel_count, output.channel_count, 2u});
  for (uint32_t channel = 0; channel < channels; ++channel)
  {
    if (input.data32[channel] == output.data32[channel])
      continue;
    std::copy_n(input.data32[channel], process->frames_count, output.data32[channel]);
  }
}

class Plugin
{
public:
  explicit Plugin(const clap_host_t* host)
    : host_(host)
    , plugin_{&kDescriptor,
              this,
              init,
              destroy,
              activate,
              deactivate,
              start_processing,
              stop_processing,
              reset,
              process,
              get_extension,
              on_main_thread}
    , worker_(&Plugin::worker_loop, this)
  {
  }

  ~Plugin()
  {
    {
      std::lock_guard lock(mutex_);
      stopping_ = true;
      ++load_generation_;
    }
    cv_.notify_one();
    if (worker_.joinable())
      worker_.join();
  }

  const clap_plugin_t* clap_plugin() const { return &plugin_; }

private:
  struct LoadedModel
  {
    std::unique_ptr<nam::DSP> left;
    std::unique_ptr<nam::DSP> right;
    bool mono_pair = false;
  };

  static Plugin& self(const clap_plugin_t* plugin) { return *static_cast<Plugin*>(plugin->plugin_data); }

  static bool CLAP_ABI init(const clap_plugin_t*) { return true; }

  static void CLAP_ABI destroy(const clap_plugin_t* plugin) { delete &self(plugin); }

  static bool CLAP_ABI activate(const clap_plugin_t* plugin, double sample_rate, uint32_t, uint32_t max_frames_count)
  {
    auto& p = self(plugin);
    {
      std::lock_guard lock(p.mutex_);
      p.sample_rate_ = sample_rate;
      p.max_frames_count_ = static_cast<int>(max_frames_count);
    }
    p.request_load_current_path();
    return true;
  }

  static void CLAP_ABI deactivate(const clap_plugin_t*) {}

  static bool CLAP_ABI start_processing(const clap_plugin_t*) { return true; }

  static void CLAP_ABI stop_processing(const clap_plugin_t*) {}

  static void CLAP_ABI reset(const clap_plugin_t*) {}

  static clap_process_status CLAP_ABI process(const clap_plugin_t* plugin, const clap_process_t* process)
  {
    if (process->audio_inputs_count == 0 || process->audio_outputs_count == 0 || !process->audio_inputs[0].data32
        || !process->audio_outputs[0].data32 || process->audio_inputs[0].channel_count < 2
        || process->audio_outputs[0].channel_count < 2)
      return CLAP_PROCESS_CONTINUE;

    auto& p = self(plugin);
    auto model = p.model_.load(std::memory_order_acquire);
    if (!model)
    {
      copy_stereo_passthrough(process);
      return CLAP_PROCESS_CONTINUE;
    }

    if (model->mono_pair)
    {
      NAM_SAMPLE* left_input[] = {process->audio_inputs[0].data32[0]};
      NAM_SAMPLE* left_output[] = {process->audio_outputs[0].data32[0]};
      NAM_SAMPLE* right_input[] = {process->audio_inputs[0].data32[1]};
      NAM_SAMPLE* right_output[] = {process->audio_outputs[0].data32[1]};
      model->left->process(left_input, left_output, static_cast<int>(process->frames_count));
      model->right->process(right_input, right_output, static_cast<int>(process->frames_count));
      return CLAP_PROCESS_CONTINUE;
    }

    NAM_SAMPLE** input = process->audio_inputs[0].data32;
    NAM_SAMPLE** output = process->audio_outputs[0].data32;
    model->left->process(input, output, static_cast<int>(process->frames_count));
    return CLAP_PROCESS_CONTINUE;
  }

  static const void* CLAP_ABI get_extension(const clap_plugin_t*, const char* id)
  {
    if (!id)
      return nullptr;
    if (std::strcmp(id, CLAP_EXT_AUDIO_PORTS) == 0)
      return &audio_ports_extension_;
    if (std::strcmp(id, CLAP_EXT_STATE) == 0)
      return &state_extension_;
    return nullptr;
  }

  static void CLAP_ABI on_main_thread(const clap_plugin_t*) {}

  static uint32_t CLAP_ABI audio_ports_count(const clap_plugin_t*, bool) { return 1; }

  static bool CLAP_ABI audio_ports_get(const clap_plugin_t*, uint32_t index, bool is_input, clap_audio_port_info_t* info)
  {
    if (index != 0 || !info)
      return false;
    info->id = 0;
    std::strncpy(info->name, is_input ? "Input" : "Output", sizeof(info->name));
    info->name[sizeof(info->name) - 1] = '\0';
    info->flags = CLAP_AUDIO_PORT_IS_MAIN;
    info->channel_count = 2;
    info->port_type = CLAP_PORT_STEREO;
    info->in_place_pair = 0;
    return true;
  }

  static bool CLAP_ABI state_save(const clap_plugin_t* plugin, const clap_ostream_t* stream)
  {
    auto& p = self(plugin);
    std::string path;
    {
      std::lock_guard lock(p.mutex_);
      path = p.model_path_;
    }

    const uint64_t size = path.size();
    return write_all(stream, kStateMagic.data(), kStateMagic.size()) && write_all(stream, &size, sizeof(size))
           && write_all(stream, path.data(), size);
  }

  static bool CLAP_ABI state_load(const clap_plugin_t* plugin, const clap_istream_t* stream)
  {
    std::array<char, kStateMagic.size()> magic{};
    uint64_t size = 0;
    if (!read_all(stream, magic.data(), magic.size()) || magic != kStateMagic || !read_all(stream, &size, sizeof(size)))
      return false;
    if (size > 64 * 1024)
      return false;

    std::string path(size, '\0');
    if (!read_all(stream, path.data(), size))
      return false;

    auto& p = self(plugin);
    {
      std::lock_guard lock(p.mutex_);
      p.model_path_ = std::move(path);
    }
    p.request_load_current_path();
    return true;
  }

  void request_load_current_path()
  {
    {
      std::lock_guard lock(mutex_);
      pending_path_ = model_path_;
      ++load_generation_;
    }
    cv_.notify_one();
  }

  void worker_loop()
  {
    for (;;)
    {
      std::string path;
      uint64_t generation = 0;
      double sample_rate = 48000.0;
      int max_frames_count = 1024;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [&] { return stopping_ || load_generation_ != worker_generation_; });
        if (stopping_)
          return;
        worker_generation_ = load_generation_;
        generation = worker_generation_;
        path = pending_path_;
        sample_rate = sample_rate_;
        max_frames_count = max_frames_count_;
      }

      if (path.empty())
      {
        model_.store({}, std::memory_order_release);
        continue;
      }

      std::shared_ptr<LoadedModel> loaded;
      std::string status;
      try
      {
        const std::filesystem::path model_path(path);
        auto left = nam::get_dsp(model_path, nam::DspLoadOptions{false});
        if (left)
        {
          left->Reset(sample_rate, max_frames_count);
          loaded = std::make_shared<LoadedModel>();
          if (left->NumInputChannels() == 1 && left->NumOutputChannels() == 1)
          {
            auto right = nam::get_dsp(model_path, nam::DspLoadOptions{false});
            if (!right)
              throw std::runtime_error("Failed to load second mono NAM model instance");
            right->Reset(sample_rate, max_frames_count);
            loaded->right = std::move(right);
            loaded->mono_pair = true;
          }
          else if (left->NumInputChannels() < 2 || left->NumOutputChannels() < 2)
          {
            throw std::runtime_error("Loaded NAM model has unsupported channel count");
          }
          loaded->left = std::move(left);
          status = "loaded";
        }
      }
      catch (const std::exception& e)
      {
        status = e.what();
      }
      catch (...)
      {
        status = "unknown load error";
      }

      {
        std::lock_guard lock(mutex_);
        if (generation != load_generation_)
          continue;
        load_status_ = std::move(status);
      }
      model_.store(std::move(loaded), std::memory_order_release);
    }
  }

  const clap_host_t* host_ = nullptr;
  clap_plugin_t plugin_{};
  std::atomic<std::shared_ptr<LoadedModel>> model_{};
  std::mutex mutex_;
  std::condition_variable cv_;
  std::thread worker_;
  std::string model_path_;
  std::string pending_path_;
  std::string load_status_;
  double sample_rate_ = 48000.0;
  int max_frames_count_ = 1024;
  uint64_t load_generation_ = 0;
  uint64_t worker_generation_ = 0;
  bool stopping_ = false;

  static const clap_plugin_audio_ports_t audio_ports_extension_;
  static const clap_plugin_state_t state_extension_;
};

const clap_plugin_audio_ports_t Plugin::audio_ports_extension_ = {Plugin::audio_ports_count, Plugin::audio_ports_get};
const clap_plugin_state_t Plugin::state_extension_ = {Plugin::state_save, Plugin::state_load};

} // namespace

const clap_plugin_descriptor_t* descriptor()
{
  return &kDescriptor;
}

const clap_plugin_t* create_plugin(const clap_host_t* host)
{
  return (new Plugin(host))->clap_plugin();
}
} // namespace nam_clap
