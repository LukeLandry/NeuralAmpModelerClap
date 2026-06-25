#include "Plugin.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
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
#include <clap/ext/gui.h>
#include <clap/ext/state.h>
#include <clap/process.h>

#include <NAM/dsp.h>
#include <NAM/get_dsp.h>

#if defined(NAM_CLAP_ENABLE_X11_GUI)
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#endif

namespace nam_clap
{

namespace
{

constexpr const char* kPluginId = "com.lukelandry.neuralampmodelerclap";
constexpr std::array<const char*, 3> kFeatures = {CLAP_PLUGIN_FEATURE_AUDIO_EFFECT, CLAP_PLUGIN_FEATURE_STEREO,
                                                  nullptr};
constexpr std::array<char, 8> kStateMagic = {'N', 'A', 'M', 'C', 'L', 'A', 'P', '1'};
constexpr uint32_t kGuiWidth = 420;
constexpr uint32_t kGuiHeight = 120;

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

std::string trim_file_dialog_output(std::string text)
{
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

std::string open_model_file_dialog()
{
  constexpr const char* command =
      "if command -v zenity >/dev/null 2>&1; then "
      "zenity --file-selection --title='Load NAM model' --file-filter='NAM models (*.nam) | *.nam'; "
      "elif command -v kdialog >/dev/null 2>&1; then "
      "kdialog --getopenfilename . '*.nam|NAM models (*.nam)'; "
      "fi 2>/dev/null";

  std::string result;
  FILE* pipe = popen(command, "r");
  if (!pipe)
    return result;

  std::array<char, 4096> buffer{};
  while (fgets(buffer.data(), static_cast<int>(buffer.size()), pipe))
    result += buffer.data();
  pclose(pipe);
  return trim_file_dialog_output(std::move(result));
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
#if defined(NAM_CLAP_ENABLE_X11_GUI)
    stop_gui_thread();
    {
      std::lock_guard lock(gui_mutex_);
      if (gui_window_)
      {
        XDestroyWindow(gui_display_, gui_window_);
        gui_window_ = 0;
      }
      if (gui_display_)
      {
        XCloseDisplay(gui_display_);
        gui_display_ = nullptr;
      }
    }
#endif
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
#if defined(NAM_CLAP_ENABLE_X11_GUI)
    if (std::strcmp(id, CLAP_EXT_GUI) == 0)
      return &gui_extension_;
#endif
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

#if defined(NAM_CLAP_ENABLE_X11_GUI)
  static bool CLAP_ABI gui_is_api_supported(const clap_plugin_t*, const char* api, bool is_floating)
  {
    return !is_floating && api && std::strcmp(api, CLAP_WINDOW_API_X11) == 0;
  }

  static bool CLAP_ABI gui_get_preferred_api(const clap_plugin_t*, const char** api, bool* is_floating)
  {
    if (!api || !is_floating)
      return false;
    *api = CLAP_WINDOW_API_X11;
    *is_floating = false;
    return true;
  }

  static bool CLAP_ABI gui_create(const clap_plugin_t* plugin, const char* api, bool is_floating)
  {
    if (!gui_is_api_supported(plugin, api, is_floating))
      return false;

    auto& p = self(plugin);
    std::lock_guard lock(p.gui_mutex_);
    if (p.gui_display_)
      return true;

    XInitThreads();
    p.gui_display_ = XOpenDisplay(nullptr);
    return p.gui_display_ != nullptr;
  }

  static void CLAP_ABI gui_destroy(const clap_plugin_t* plugin)
  {
    auto& p = self(plugin);
    p.stop_gui_thread();

    std::lock_guard lock(p.gui_mutex_);
    if (p.gui_window_)
    {
      XDestroyWindow(p.gui_display_, p.gui_window_);
      p.gui_window_ = 0;
    }
    if (p.gui_display_)
    {
      XCloseDisplay(p.gui_display_);
      p.gui_display_ = nullptr;
    }
    p.gui_visible_ = false;
  }

  static bool CLAP_ABI gui_set_scale(const clap_plugin_t*, double) { return true; }

  static bool CLAP_ABI gui_get_size(const clap_plugin_t*, uint32_t* width, uint32_t* height)
  {
    if (!width || !height)
      return false;
    *width = kGuiWidth;
    *height = kGuiHeight;
    return true;
  }

  static bool CLAP_ABI gui_can_resize(const clap_plugin_t*) { return false; }
  static bool CLAP_ABI gui_get_resize_hints(const clap_plugin_t*, clap_gui_resize_hints_t*) { return false; }
  static bool CLAP_ABI gui_adjust_size(const clap_plugin_t*, uint32_t*, uint32_t*) { return false; }
  static bool CLAP_ABI gui_set_size(const clap_plugin_t*, uint32_t width, uint32_t height)
  {
    return width == kGuiWidth && height == kGuiHeight;
  }

  static bool CLAP_ABI gui_set_parent(const clap_plugin_t* plugin, const clap_window_t* window)
  {
    if (!window || !window->api || std::strcmp(window->api, CLAP_WINDOW_API_X11) != 0 || !window->x11)
      return false;

    auto& p = self(plugin);
    std::lock_guard lock(p.gui_mutex_);
    if (!p.gui_display_)
      return false;
    if (p.gui_window_)
      XDestroyWindow(p.gui_display_, p.gui_window_);

    const int screen = DefaultScreen(p.gui_display_);
    p.gui_window_ = XCreateSimpleWindow(p.gui_display_, window->x11, 0, 0, kGuiWidth, kGuiHeight, 0,
                                        BlackPixel(p.gui_display_, screen), WhitePixel(p.gui_display_, screen));
    if (!p.gui_window_)
      return false;

    XSelectInput(p.gui_display_, p.gui_window_, ExposureMask | ButtonPressMask | StructureNotifyMask);
    XStoreName(p.gui_display_, p.gui_window_, "NeuralAmpModelerClap");
    XFlush(p.gui_display_);
    return true;
  }

  static bool CLAP_ABI gui_set_transient(const clap_plugin_t*, const clap_window_t*) { return false; }
  static void CLAP_ABI gui_suggest_title(const clap_plugin_t*, const char*) {}

  static bool CLAP_ABI gui_show(const clap_plugin_t* plugin)
  {
    auto& p = self(plugin);
    {
      std::lock_guard lock(p.gui_mutex_);
      if (!p.gui_display_ || !p.gui_window_)
        return false;
      XMapWindow(p.gui_display_, p.gui_window_);
      XFlush(p.gui_display_);
      p.gui_visible_ = true;
    }
    p.start_gui_thread();
    return true;
  }

  static bool CLAP_ABI gui_hide(const clap_plugin_t* plugin)
  {
    auto& p = self(plugin);
    std::lock_guard lock(p.gui_mutex_);
    if (!p.gui_display_ || !p.gui_window_)
      return false;
    XUnmapWindow(p.gui_display_, p.gui_window_);
    XFlush(p.gui_display_);
    p.gui_visible_ = false;
    return true;
  }
#endif

  void request_load_current_path()
  {
    {
      std::lock_guard lock(mutex_);
      pending_path_ = model_path_;
      ++load_generation_;
    }
    cv_.notify_one();
  }

  void set_model_path(std::string path)
  {
    if (path.empty())
      return;
    {
      std::lock_guard lock(mutex_);
      model_path_ = std::move(path);
      load_status_ = "loading";
    }
    request_load_current_path();
  }

#if defined(NAM_CLAP_ENABLE_X11_GUI)
  void start_gui_thread()
  {
    if (gui_thread_.joinable())
      return;
    gui_stop_.store(false, std::memory_order_release);
    gui_thread_ = std::thread(&Plugin::gui_loop, this);
  }

  void stop_gui_thread()
  {
    gui_stop_.store(true, std::memory_order_release);
    if (gui_thread_.joinable())
      gui_thread_.join();
  }

  void gui_loop()
  {
    while (!gui_stop_.load(std::memory_order_acquire))
    {
      bool choose_file = false;
      {
        std::lock_guard lock(gui_mutex_);
        if (gui_display_ && gui_window_ && gui_visible_)
        {
          while (XPending(gui_display_) > 0)
          {
            XEvent event{};
            XNextEvent(gui_display_, &event);
            if (event.type == ButtonPress && event.xbutton.x >= 16 && event.xbutton.x <= 132 && event.xbutton.y >= 72
                && event.xbutton.y <= 104)
              choose_file = true;
          }
          draw_gui_locked();
        }
      }

      if (choose_file)
      {
        const std::string path = open_model_file_dialog();
        if (!path.empty())
          set_model_path(path);
      }

      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }

  void draw_gui_locked()
  {
    std::string path;
    std::string status;
    {
      std::lock_guard lock(mutex_);
      path = model_path_.empty() ? "No model selected" : model_path_;
      status = load_status_.empty() ? "idle" : load_status_;
    }

    const int screen = DefaultScreen(gui_display_);
    GC gc = DefaultGC(gui_display_, screen);
    XSetForeground(gui_display_, gc, WhitePixel(gui_display_, screen));
    XFillRectangle(gui_display_, gui_window_, gc, 0, 0, kGuiWidth, kGuiHeight);
    XSetForeground(gui_display_, gc, BlackPixel(gui_display_, screen));
    constexpr const char* title = "NeuralAmpModelerClap";
    XDrawString(gui_display_, gui_window_, gc, 16, 24, title, static_cast<int>(std::strlen(title)));

    const std::string status_line = "Status: " + status;
    const std::string path_line = "Model: " + path;
    XDrawString(gui_display_, gui_window_, gc, 16, 46, status_line.c_str(), static_cast<int>(status_line.size()));
    XDrawString(gui_display_, gui_window_, gc, 16, 64, path_line.c_str(), static_cast<int>(std::min<size_t>(path_line.size(), 70)));

    XDrawRectangle(gui_display_, gui_window_, gc, 16, 72, 116, 32);
    XDrawString(gui_display_, gui_window_, gc, 32, 93, "Load Model", 10);
    XFlush(gui_display_);
  }
#endif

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

#if defined(NAM_CLAP_ENABLE_X11_GUI)
  std::mutex gui_mutex_;
  std::thread gui_thread_;
  std::atomic_bool gui_stop_{false};
  Display* gui_display_ = nullptr;
  Window gui_window_ = 0;
  bool gui_visible_ = false;
#endif

  static const clap_plugin_audio_ports_t audio_ports_extension_;
  static const clap_plugin_state_t state_extension_;
#if defined(NAM_CLAP_ENABLE_X11_GUI)
  static const clap_plugin_gui_t gui_extension_;
#endif
};

const clap_plugin_audio_ports_t Plugin::audio_ports_extension_ = {Plugin::audio_ports_count, Plugin::audio_ports_get};
const clap_plugin_state_t Plugin::state_extension_ = {Plugin::state_save, Plugin::state_load};
#if defined(NAM_CLAP_ENABLE_X11_GUI)
const clap_plugin_gui_t Plugin::gui_extension_ = {Plugin::gui_is_api_supported,
                                                  Plugin::gui_get_preferred_api,
                                                  Plugin::gui_create,
                                                  Plugin::gui_destroy,
                                                  Plugin::gui_set_scale,
                                                  Plugin::gui_get_size,
                                                  Plugin::gui_can_resize,
                                                  Plugin::gui_get_resize_hints,
                                                  Plugin::gui_adjust_size,
                                                  Plugin::gui_set_size,
                                                  Plugin::gui_set_parent,
                                                  Plugin::gui_set_transient,
                                                  Plugin::gui_suggest_title,
                                                  Plugin::gui_show,
                                                  Plugin::gui_hide};
#endif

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
