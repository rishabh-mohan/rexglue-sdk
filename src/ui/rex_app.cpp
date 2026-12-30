/**
 * @file        ui/rex_app.cpp
 * @brief       ReXApp implementation - compiled as part of the consumer executable
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <rex/rex_app.h>

#include <cstdlib>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/perf/counter.h>
#include <rex/ui/flags.h>
#include <rex/kernel/crt/heap.h>
#include <rex/filesystem.h>
#include <rex/logging/sink.h>
#include <rex/logging.h>
#include <rex/audio/audio_system.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>
#include <rex/ui/overlay/achievement_toast.h>
#include <rex/ui/overlay/achievements_overlay.h>
#include <rex/ui/overlay/console_overlay.h>
#include <rex/ui/overlay/debug_overlay.h>
#include <rex/ui/overlay/shader_compile_notice.h>
#include <rex/ui/overlay/settings_overlay.h>
#include <rex/audio/audio_system.h>
#include <rex/audio/sdl/sdl_audio_system.h>
#include <rex/input/input_system.h>
#if REXGLUE_HEADLESS
#include <rex/audio/nop/nop_audio_system.h>
#include <rex/input/device_assignment.h>
#include <rex/input/nop/nop_input_driver.h>
#ifdef __ANDROID__
#include <rex/input/portal/emulated_toypad.h>
REXCVAR_DECLARE(bool, toypad_emulation);
#endif
#endif
#include <rex/kernel/init.h>
#include <rex/string/numeric.h>
#include <rex/system.h>
#include <rex/system/achievement_manager.h>
#include <rex/system/gpu_plugin.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xthread.h>
#include <rex/ui/graphics_provider.h>
#include <rex/ui/keybinds.h>
#include <rex/ui/renderdoc_capture.h>
#include <rex/version.h>

#include <fmt/format.h>
#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <thread>
#include <vector>

REXCVAR_DEFINE_STRING(gpu_plugin, "", "GPU",
                      "GPU emulation plugin to load at startup (e.g. 'xenos'); empty disables "
                      "GPU emulation")
    .lifecycle(rex::cvar::Lifecycle::kInitOnly);

REXCVAR_DEFINE_STRING(gpu_backend, "any", "GPU",
                      "Graphics backend the GPU plugin should construct: 'any' (plugin's own "
                      "preference), 'd3d12' or 'vulkan'")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(pause_safe_order, true, "UI/Window",
                    "Pause and unpause the guest without allocating, logging, taking the object "
                    "table lock or waiting on the audio workers while guest threads are stopped: "
                    "the pause keeps the threads it suspended and the unpause resumes them first. "
                    "Off: the original order, which can hang when the guest pauses");

REXCVAR_DEFINE_INT32(debug_pause_cycle_ms, 0, "UI/Window",
                     "Debug (pause test G): 15 s after the guest starts, pause and unpause it "
                     "from the UI thread every N ms through the normal pause path. 0 = off");

REXCVAR_DEFINE_INT32(debug_pause_cycle_count, 0, "UI/Window",
                     "Debug: stop debug_pause_cycle_ms after N full pause/unpause cycles, "
                     "ending unpaused. 0 = unlimited");

namespace rex {

namespace {

// pause_safe_order: what SetGuestPaused(true) suspended, so that SetGuestPaused(false) can
// resume it without the object table (lock T, an allocation) while guest threads are stopped.
// An entry whose Suspend failed stays, with suspended = false: dropping a reference while the
// guest is stopped could run an XThread destructor, which frees memory and takes locks.
// Touched on the UI thread only (focus events), like guest_paused_. Never destroyed, so a
// process that exits while paused does not release thread references after the kernel is gone.
struct SafeOrderPause {
  struct Entry {
    rex::system::object_ref<rex::system::XThread> thread;
    bool suspended = false;
  };
  std::vector<Entry> entries;
  bool active = false;  // the current pause took this path, so its unpause must take it too
};

SafeOrderPause& GetSafeOrderPause() {
  static auto* state = new SafeOrderPause();
  return *state;
}

// debug_pause_cycle_ms: a host thread that asks the UI thread to pause and unpause the guest.
// Never destroyed; ReXApp::OnDestroy stops and joins the thread.
struct DebugPauseCycle {
  std::thread thread;
  std::mutex mutex;
  std::condition_variable cv;
  bool stop = false;                  // guarded by mutex
  std::atomic<bool> stopping{false};  // checked by toggles already posted to the UI thread
};

DebugPauseCycle& GetDebugPauseCycle() {
  static auto* state = new DebugPauseCycle();
  return *state;
}

void StopDebugPauseCycle() {
  auto& cycle = GetDebugPauseCycle();
  cycle.stopping.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lock(cycle.mutex);
    cycle.stop = true;
  }
  cycle.cv.notify_all();
  if (cycle.thread.joinable()) {
    cycle.thread.join();
  }
}

}  // namespace

// --- ReXApp ---

ReXApp::~ReXApp() = default;

ReXApp::ReXApp(ui::WindowedAppContext& ctx, std::string_view name, PPCImageInfo ppc_info,
               std::string_view usage)
    : WindowedApp(ctx, name, usage), ppc_info_(ppc_info) {}

std::unique_ptr<ui::ImGuiDialog> ReXApp::CreateAchievementsOverlay() {
  if (!runtime_ || !runtime_->kernel_state() || !imgui_drawer_ || !immediate_drawer_) {
    return nullptr;
  }
  return std::make_unique<ui::AchievementsOverlayDialog>(
      imgui_drawer_.get(), immediate_drawer_.get(), runtime_.get(), &achievements());
}

std::unique_ptr<ui::AchievementNotificationDialog> ReXApp::CreateAchievementNotificationDialog() {
  if (!imgui_drawer_ || !immediate_drawer_ || !runtime_) {
    return nullptr;
  }
  return std::make_unique<ui::AchievementToastDialog>(imgui_drawer_.get(), immediate_drawer_.get(),
                                                      runtime_.get());
}

system::AchievementManager& ReXApp::achievements() const {
  assert_not_null(runtime_);
  assert_not_null(runtime_->kernel_state());
  return runtime_->kernel_state()->achievements();
}

bool ReXApp::OnInitialize() {
  if (!SetupEnvironment())
    return false;
  if (!SetupPresentation())
    return false;

  // Ported from TheSimpsonsGameRecomp's SDK fork: SetGuestFrameStats was
  // declared and wired into the F3 debug overlay's constructor, but nothing
  // ever called it - the "Guest: FPS" line was dead, always skipped by the
  // `stats.frame_count > 0` check in debug_overlay.cpp. Feed it from the same
  // fps / frame_time_us counters the perf_log_csv logger uses (set every swap
  // in command_processor.cpp), so the overlay shows live numbers.
  SetGuestFrameStats([]() -> ui::FrameStats {
    static uint64_t overlay_frame_counter = 0;
    ++overlay_frame_counter;
    ui::FrameStats stats;
    stats.frame_time_ms =
        double(rex::perf::GetSnapshotCounter(rex::perf::CounterId::kFrameTimeUs)) / 1000.0;
    stats.fps = double(rex::perf::GetSnapshotCounter(rex::perf::CounterId::kFps));
    stats.frame_count = overlay_frame_counter;
    return stats;
  });

  // Breadcrumbs for a launch that dies before the runtime exists: a log that
  // stops at one of these names the step, which nothing else would.
  REXLOG_INFO("Startup: resolving paths");
  auto paths = OnFinalizePaths(resolved_defaults_, MakeResumeCallback());
  if (!paths) {
    // Async: consumer will invoke resume when ready. OnInitialize returns
    // true so the event loop keeps pumping (wizard dialogs render).
    return true;
  }

  REXLOG_INFO("Startup: constructing the runtime");
  if (!ConstructRuntime(*paths))
    return false;
  REXLOG_INFO("Startup: launching the module");
  LaunchModule();
  return true;
}

bool ReXApp::SetupEnvironment() {
  auto exe_dir = rex::filesystem::GetExecutableFolder();

  // Load the config before any path cvar is read. It used to be loaded only
  // after the paths had been resolved, which meant game_data_root and its
  // siblings had to arrive on the command line even when the .toml listed
  // them - every launch needed a wrapper script just to pass paths.
  //
  // Safe with respect to precedence: cvar sources are ranked, and a value from
  // the config (kConfig) never overwrites one already set from the command line
  // (kCommandLine), so explicit flags still win over the file.
  const std::filesystem::path startup_config_path =
      exe_dir / (std::string(GetName()) + ".toml");
  if (std::filesystem::exists(startup_config_path)) {
    rex::cvar::LoadConfig(startup_config_path);
  }

  std::filesystem::path game_dir;
  std::string game_data_cvar = REXCVAR_GET(game_data_root);
  if (!game_data_cvar.empty()) {
    game_dir = game_data_cvar;
  }

  // User data: cvar override, or platform user directory
  std::filesystem::path user_dir;
  std::string user_data_cvar = REXCVAR_GET(user_data_root);
  if (!user_data_cvar.empty()) {
    user_dir = user_data_cvar;
  } else {
#if REXGLUE_HEADLESS
    // adb shell has no usable HOME (it is "/"), so the XDG fallback in
    // GetUserFolder would point at an unwritable /.local/share.
    user_dir = exe_dir / "user_data";
#else
    user_dir = rex::filesystem::GetUserFolder() / GetName();
#endif
  }

  // Update data: cvar override, or empty (opt-in)
  std::filesystem::path update_dir;
  std::string update_data_cvar = REXCVAR_GET(update_data_root);
  if (!update_data_cvar.empty()) {
    update_dir = update_data_cvar;
  }

  // Cache: cvar override, or user_dir/cache
  std::filesystem::path cache_dir;
  std::string cache_root_cvar = REXCVAR_GET(cache_root);
  if (!cache_root_cvar.empty()) {
    cache_dir = cache_root_cvar;
  } else {
    cache_dir = user_dir / "cache";
  }

  std::filesystem::path metadata_dir;
  std::string metadata_root_cvar = REXCVAR_GET(metadata_root);
  if (!metadata_root_cvar.empty()) {
    metadata_dir = metadata_root_cvar;
  }

  PathConfig path_config{game_dir,  user_dir,     update_dir,
                         cache_dir, metadata_dir, exe_dir / (std::string(GetName()) + ".toml")};
  OnConfigurePaths(path_config);
  game_data_root_ = path_config.game_data_root;
  user_data_root_ = path_config.user_data_root;
  update_data_root_ = path_config.update_data_root;
  cache_root_ = path_config.cache_root;
  metadata_root_ = path_config.metadata_root;
  config_path_ = path_config.config_path;
  resolved_defaults_ = std::move(path_config);

  // Load config FIRST so log cvars have final values
  if (std::filesystem::exists(config_path_))
    rex::cvar::LoadConfig(config_path_);

  // Late-phase logging
  std::string log_file_cvar = REXCVAR_GET(log_file);
  std::string log_level_str = REXCVAR_GET(log_level);
  if (REXCVAR_GET(log_verbose) && log_level_str == "info")
    log_level_str = "trace";

  auto category_levels = rex::ParseCategoryLevelsFromConfig(config_path_);
  auto log_config = rex::BuildLogConfig(log_file_cvar.empty() ? nullptr : log_file_cvar.c_str(),
                                        log_level_str, category_levels);
  if (log_file_cvar.empty()) {
    log_config.app_name = std::string(GetName());
    log_config.log_dir = (exe_dir / "logs").string();
  }

  rex::InitLogging(log_config);
  rex::RegisterLogLevelCallback();

  log_sink_ = std::make_shared<rex::LogCaptureSink>();
  rex::AddSink(log_sink_);

  OnPostInitLogging();

  if (std::filesystem::exists(config_path_))
    REXLOG_DEBUG("Loaded config: {}", config_path_.filename().string());

  REXLOG_DEBUG("{} starting", GetName());
  if (!game_data_root_.empty()) {
    REXLOG_DEBUG("  Game directory: {}", game_data_root_.string());
  }
  if (!user_data_root_.empty()) {
    REXLOG_DEBUG("  User data:      {}", user_data_root_.string());
  }
  if (!update_data_root_.empty()) {
    REXLOG_DEBUG("  Update data:    {}", update_data_root_.string());
  }
  REXLOG_DEBUG("  Cache root:     {}", cache_root_.string());
  if (!metadata_root_.empty()) {
    REXLOG_DEBUG("  Metadata root:  {}", metadata_root_.string());
  }

  return true;
}

bool ReXApp::ConstructRuntime(const PathConfig& paths) {
  if (paths.game_data_root.empty()) {
    auto msg = std::string("--game_data_root was not provided.");
    REXLOG_ERROR("{}", msg);
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
    return false;
  }
  if (!std::filesystem::is_directory(paths.game_data_root)) {
    auto msg = fmt::format("--game_data_root does not exist: {}", paths.game_data_root.string());
    REXLOG_ERROR("{}", msg);
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
    return false;
  }

  game_data_root_ = paths.game_data_root;
  user_data_root_ = paths.user_data_root;
  update_data_root_ = paths.update_data_root;
  cache_root_ = paths.cache_root;
  metadata_root_ = paths.metadata_root;

  runtime_ =
      std::make_unique<rex::Runtime>(paths.game_data_root, paths.user_data_root,
                                     paths.update_data_root, paths.cache_root, paths.metadata_root);
  runtime_->set_app_context(&app_context());

  // Window and ImGui drawer already exist from SetupPresentation; publish them
  // to the runtime before Setup so hooks and native rendering see them.
  if (window_) {
    runtime_->set_display_window(window_.get());
  }
  if (imgui_drawer_) {
    runtime_->set_imgui_drawer(imgui_drawer_.get());
  }

  auto status = runtime_->Setup(ppc_info_, std::move(config_));
  if (XFAILED(status)) {
    REXLOG_ERROR("Runtime setup failed: {:08X}", status);
    return false;
  }

  if (window_ && runtime_->input_system()) {
    static_cast<rex::input::InputSystem*>(runtime_->input_system())->AttachWindow(window_.get());
  }

  if (ppc_info_.register_modules) {
    ppc_info_.register_modules(runtime_->kernel_state());
  }

  if (imgui_drawer_) {
    auto* input_sys = static_cast<rex::input::InputSystem*>(runtime_->input_system());
    if (input_sys) {
      input_sys->SetActiveCallback([this]() {
        if (!debug_overlay_ && !console_overlay_ && !settings_overlay_ && !achievements_overlay_)
          return true;
        return !imgui_drawer_->GetIO().WantCaptureMouse;
      });
    }
  }

  std::string xex_image = "game:\\default.xex";
  OnLoadXexImage(xex_image);

  // Mirrors the game:\ / d:\ -> game_data_root mapping in Runtime::SetupVfs.
  {
    constexpr std::string_view kGameDevice = "game:\\";
    constexpr std::string_view kDDevice = "d:\\";
    std::string_view tail = xex_image;
    if (tail.starts_with(kGameDevice)) {
      tail.remove_prefix(kGameDevice.size());
    } else if (tail.starts_with(kDDevice)) {
      tail.remove_prefix(kDDevice.size());
    }
    std::string host_tail{tail};
    std::replace(host_tail.begin(), host_tail.end(), '\\', '/');
    auto xex_host = paths.game_data_root / host_tail;
    if (!std::filesystem::is_regular_file(xex_host)) {
      auto msg = fmt::format("Entrypoint XEX not found: {}", xex_host.string());
      REXLOG_ERROR("{}", msg);
      rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
      return false;
    }
  }

  status = runtime_->LoadXexImage(xex_image);
  if (XFAILED(status)) {
    auto msg = fmt::format("Failed to load XEX ({}): {:08X}", xex_image, status);
    REXLOG_ERROR("{}", msg);
    rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
    return false;
  }

  OnPostLoadXexImage();

  if (ppc_info_.rexcrt_heap) {
    if (!rex::kernel::crt::InitHeap(REXCVAR_GET(rexcrt_heap_size_mb), runtime_->memory())) {
      REXLOG_ERROR("Failed to initialize rexcrt heap");
      return false;
    }
  }

  OnPostSetup();

  return true;
}

bool ReXApp::SetupPresentation() {
#if REXGLUE_HEADLESS
  // Headless host (headless_main.cpp): no window, presenter, ImGui overlays or
  // SDL subsystem of any kind. SDL's Android video/audio/gamepad code needs a
  // JavaVM that an executable started from `adb shell` never gets, so audio
  // and input use the nop backends.
  config_.gpu_plugin = REXCVAR_GET(gpu_plugin);
  config_.audio_factory = REX_AUDIO_BACKEND(rex::audio::nop::NopAudioSystem);
  config_.input_factory = [](bool) -> std::unique_ptr<rex::system::IInputSystem> {
    auto input = std::make_unique<rex::input::InputSystem>(nullptr);
    input->AddDriver(std::make_unique<rex::input::nop::NopInputDriver>(nullptr, 0));
    input->SetDeviceAssignment(std::make_unique<rex::input::SlotAssignment>());
#ifdef __ANDROID__
    // Android headless: the emulated ToyPad (loopback TCP listener, port 9191)
    // so the guest finds a portal and a PC-side sidecar can place tags through
    // `adb forward`. The nop pad above takes scripted input the same way.
    if (REXCVAR_GET(toypad_emulation)) {
      REXLOG_INFO("Portal: using the emulated ToyPad (headless).");
      input->SetPortal(std::make_unique<rex::input::EmulatedToypad>());
    }
#endif
    return input;
  };
  config_.kernel_init = rex::kernel::InitializeKernel;

  OnPreSetup(config_);

#ifdef __ANDROID__
  // Android headless: run guest GPU emulation without a presenter. The runtime
  // then builds a no-presentation provider (Vulkan without VK_KHR_surface) in
  // SetupGuestGpu, and guest swaps are dropped.
  if (!config_.graphics && !config_.gpu_plugin.empty()) {
    config_.graphics = rex::system::LoadGpuPlugin(config_.gpu_plugin, REXCVAR_GET(gpu_backend));
    if (!config_.graphics) {
      REXLOG_ERROR("Headless: failed to load GPU plugin '{}'. See log for details.",
                   config_.gpu_plugin);
      return false;
    }
    REXLOG_INFO("Headless: GPU plugin '{}' loaded (backend '{}'), no presenter",
                config_.gpu_plugin, REXCVAR_GET(gpu_backend));
  }
#else
  // Presentation needs a window; GPU emulation is not wired up headless yet.
  if (config_.graphics || !config_.gpu_plugin.empty()) {
    REXLOG_WARN("Headless: ignoring GPU plugin '{}'; running without GPU emulation",
                config_.gpu_plugin);
    config_.graphics.reset();
    config_.gpu_plugin.clear();
  }
#endif
  // Guest XAM dialogs need an ImGui drawer to ever close; with none they would
  // hang the calling guest thread. The kernel's `headless` cvar auto-answers.
  if (!rex::cvar::Query<bool>("headless") && !rex::cvar::SetFlagByName("headless", "true")) {
    REXLOG_WARN("Headless: could not set the 'headless' cvar; guest dialogs may hang");
  }
  REXLOG_INFO("Startup: headless (no window, nop audio/input)");
  return true;
#else
  config_.gpu_plugin = REXCVAR_GET(gpu_plugin);
  config_.audio_factory = REX_AUDIO_BACKEND(rex::audio::sdl::SDLAudioSystem);
  config_.input_factory = REX_INPUT_BACKEND(rex::input::CreateDefaultInputSystem);
  config_.kernel_init = rex::kernel::InitializeKernel;

  OnPreSetup(config_);

  if (!config_.graphics && !config_.gpu_plugin.empty()) {
    config_.graphics = rex::system::LoadGpuPlugin(config_.gpu_plugin, REXCVAR_GET(gpu_backend));
    if (!config_.graphics) {
      // Fatal by design: no silent headless fallback.
      auto msg =
          fmt::format("Failed to load GPU plugin '{}'. See log for details.", config_.gpu_plugin);
      REXLOG_ERROR("{}", msg);
      rex::ShowSimpleMessageBox(rex::SimpleMessageBoxType::Error, msg);
      return false;
    }
  }

  if (config_.graphics) {
    X_STATUS status = config_.graphics->SetupPresentation(&app_context());
    if (XFAILED(status)) {
      REXLOG_ERROR("Graphics presentation setup failed: {:08X}", status);
      return false;
    }
  }

  // Create window
  window_ = rex::ui::Window::Create(app_context(), GetName(), 1280, 720);
  if (!window_) {
    REXLOG_ERROR("Failed to create window");
    return false;
  }

  // Set window title with SDK build stamp
  std::string title = std::string(GetName()) + " " + REXGLUE_BUILD_TITLE;
  window_->SetTitle(title);

  window_->AddListener(this);
  window_->AddInputListener(this, 0);

  if (REXCVAR_GET(fullscreen)) {
    window_->SetFullscreen(true);
  }
  rex::cvar::RegisterChangeCallback("fullscreen", [this](std::string_view, std::string_view value) {
    if (window_) {
      window_->SetFullscreen(rex::string::from_string<bool>(value, false));
    }
  });
  window_->Open();

  auto* graphics_system = config_.graphics.get();
  if (graphics_system && graphics_system->presenter()) {
    // SDK mode: the emulated-Xenos presenter drives the overlays.
    auto* presenter = graphics_system->presenter();
    auto* provider = graphics_system->provider();
    if (provider) {
      immediate_drawer_ = provider->CreateImmediateDrawer();
      if (immediate_drawer_) {
        immediate_drawer_->SetPresenter(presenter);
        SetupOverlays(presenter, immediate_drawer_.get());
      }
    }
    window_->SetPresenter(presenter);
    REXLOG_INFO("Startup: presenter attached to the window");
  } else if (!graphics_system) {
    // Detached mode: the app brings its own renderer and drives its own paint
    // loop. ReXApp owns the returned drawer via immediate_drawer_.
    immediate_drawer_ = OnCreateImmediateDrawer();
    if (immediate_drawer_) {
      SetupOverlays(/*presenter=*/nullptr, immediate_drawer_.get());
      // No window_->SetPresenter, no drawer SetPresenter: the app owns the
      // surface and the present cadence.
    }
  }

  return true;
#endif  // REXGLUE_HEADLESS
}

void ReXApp::SetupOverlays(rex::ui::Presenter* presenter, rex::ui::ImmediateDrawer* drawer) {
  imgui_drawer_ = std::make_unique<rex::ui::ImGuiDrawer>(
      window_.get(), 64, [this](ImFontAtlas* atlas) { OnConfigureFonts(atlas); },
      [this](ImGuiStyle& imgui_style, rex::ui::Style& ui_style) {
        OnConfigureStyle(imgui_style, ui_style);
      });
  // presenter is nullptr in detached mode; ImGuiDrawer tolerates that and the
  // gated eager font upload in SetImmediateDrawer is skipped (font uploads
  // lazily on the first Draw instead).
  imgui_drawer_->SetPresenterAndImmediateDrawer(presenter, drawer);
  REXLOG_INFO("Startup: overlays ready");
  rex::ui::RegisterBind("bind_debug_overlay", "F3", "Toggle debug overlay", [this] {
    if (debug_overlay_) {
      debug_overlay_.reset();
    } else {
      debug_overlay_ =
          std::make_unique<ui::DebugOverlayDialog>(imgui_drawer_.get(), frame_stats_provider_);
    }
  });
  rex::ui::RegisterBind("bind_console", "Backtick", "Toggle console overlay", [this] {
    if (console_overlay_) {
      console_overlay_.reset();
    } else {
      console_overlay_ = std::make_unique<ui::ConsoleDialog>(imgui_drawer_.get(), log_sink_);
    }
  });
  // Alt+Enter is the convention for this everywhere else, so it is the default. Going
  // windowed also applies the windowed size, since a window that has only ever been
  // fullscreen still carries whatever size it was created with.
  rex::ui::RegisterBind("bind_fullscreen", "Alt+Return",
                        "Toggle between borderless fullscreen and a window", [this] {
                          if (!window_) {
                            return;
                          }
                          bool go_fullscreen = !window_->IsFullscreen();
                          if (go_fullscreen) {
                            window_->SetFullscreen(true);
                          } else {
                            window_->SetFullscreen(false);
                            window_->SetDesiredLogicalSize(
                                uint32_t(std::max(1, REXCVAR_GET(windowed_width))),
                                uint32_t(std::max(1, REXCVAR_GET(windowed_height))));
                          }
                          // Keep the cvar in step, so the settings overlay shows the truth
                          // and the state is what gets saved.
                          REXCVAR_SET(fullscreen, go_fullscreen);
                        });

  rex::ui::RegisterBind("bind_settings", "F4", "Toggle settings overlay", [this] {
    if (settings_overlay_) {
      settings_overlay_.reset();
    } else {
      settings_overlay_ = std::make_unique<ui::SettingsDialog>(imgui_drawer_.get(), config_path_);
    }
  });
  // Capture the next frame with RenderDoc. The usual F12 route is unusable on
  // this machine: FPS Monitor registers its own Vulkan layer under the name
  // VK_LAYER_RENDERDOC_Capture, so RenderDoc's key handling never gets a look
  // in. This goes through the in-app API instead, which needs nothing but the
  // process having been launched under RenderDoc.
  rex::ui::RegisterBind("bind_renderdoc_capture", "F9", "Trigger a RenderDoc frame capture",
                        [] { rex::ui::TriggerRenderDocCapture(); });
  rex::ui::RegisterBind("bind_achievements", "F7", "Toggle achievements overlay", [this] {
    if (achievements_overlay_) {
      achievements_overlay_.reset();
    } else {
      achievements_overlay_ = CreateAchievementsOverlay();
    }
  });

  OnCreateDialogs(imgui_drawer_.get());
  REXLOG_INFO("Startup: dialogs registered");
}

void ReXApp::LaunchModule() {
  app_context().CallInUIThreadDeferred([this]() {
    // Register the achievement notification callback now that the runtime and
    // KernelState are guaranteed to exist. Done here (not OnCreateDialogs)
    // because KernelState is null during SetupPresentation.
    if (!achievement_notification_) {
      achievement_notification_ =
          std::shared_ptr<ui::AchievementNotificationDialog>(CreateAchievementNotificationDialog());
    }
    if (achievement_notification_ && achievement_notification_listener_ == 0 && runtime_ &&
        runtime_->kernel_state()) {
      std::weak_ptr<ui::AchievementNotificationDialog> notification = achievement_notification_;
      achievement_notification_listener_ = achievements().RegisterNotificationCallback(
          [notification](const rex::system::AchievementEvent& event) {
            if (auto dialog = notification.lock()) {
              dialog->Push(event);
            }
          });
    }

    if (!shader_compile_notice_ && imgui_drawer_ && runtime_) {
      auto* runtime = runtime_.get();
      shader_compile_notice_ = std::make_unique<ui::ShaderCompileNoticeDialog>(
          imgui_drawer_.get(), [runtime](uint32_t& done, uint32_t& total) {
            auto* graphics = runtime->graphics_system();
            return graphics && graphics->GetCompileProgress(done, total);
          });
    }

    OnPreLaunchModule();
    if (app_context().HasQuitFromUIThread()) {
      return;
    }

    auto main_thread = runtime_->PrepareModuleLaunch();
    if (!main_thread) {
      REXLOG_ERROR("Failed to launch module");
      app_context().QuitFromUIThread();
      return;
    }

    auto* graphics_system = runtime_->graphics_system();
    if (graphics_system && !runtime_->cache_root().empty()) {
      uint32_t title_id = runtime_->kernel_state()->title_id();
      if (title_id != 0) {
        REXLOG_INFO("Initializing shader storage for title {:08X}...", title_id);
        graphics_system->InitializeShaderStorage(runtime_->cache_root(), title_id, true);
      }
    }

    OnPostLaunchModule(main_thread.get());
    main_thread->Resume();

    module_thread_ = std::thread([this, main_thread = std::move(main_thread)]() mutable {
      main_thread->Wait(0, 0, 0, nullptr);
      OnGuestThreadExit(main_thread.get());
      REXLOG_INFO("Execution complete");
      if (!shutting_down_.load(std::memory_order_acquire)) {
        app_context().CallInUIThread([this]() { app_context().QuitFromUIThread(); });
      }
    });

    // debug_pause_cycle_ms (default 0 = off), for pause test G: the toggles go through the
    // normal SetGuestPaused path, so pause_safe_order and guest_suspend_guard apply as usual.
    const int32_t cycle_ms = REXCVAR_GET(debug_pause_cycle_ms);
    auto& cycle = GetDebugPauseCycle();
    if (cycle_ms > 0 && !cycle.thread.joinable()) {
      const int32_t cycle_count = std::max<int32_t>(0, REXCVAR_GET(debug_pause_cycle_count));
      REXLOG_INFO("Debug pause cycle: every {} ms, {} cycles (0 = unlimited), first pause in 15 s",
                  cycle_ms, cycle_count);
      cycle.thread = std::thread([this, cycle_ms, cycle_count, &cycle]() {
        // True if the whole duration passed without a stop request.
        auto wait = [&cycle](std::chrono::milliseconds duration) {
          std::unique_lock<std::mutex> lock(cycle.mutex);
          return !cycle.cv.wait_for(lock, duration, [&cycle] { return cycle.stop; });
        };
        if (!wait(std::chrono::seconds(15))) {
          return;
        }
        for (int64_t done = 0; cycle_count == 0 || done < cycle_count; ++done) {
          for (bool pause : {true, false}) {
            app_context().CallInUIThread([this, pause, &cycle]() {
              if (!cycle.stopping.load(std::memory_order_acquire)) {
                SetGuestPaused(pause);
              }
            });
            if (!wait(std::chrono::milliseconds(cycle_ms))) {
              return;
            }
          }
        }
      });
    }
  });
}

std::function<void(PathConfig)> ReXApp::MakeResumeCallback() {
  return [this](PathConfig paths) {
    if (shutting_down_.load(std::memory_order_acquire))
      return;
    if (!ConstructRuntime(std::move(paths))) {
      app_context().QuitFromUIThread();
      return;
    }
    LaunchModule();
  };
}

void ReXApp::OnKeyDown(ui::KeyEvent& e) {
  rex::ui::ProcessKeyEvent(e);
}

void ReXApp::OnClosing(ui::UIEvent& e) {
  (void)e;
  REXLOG_INFO("Window closing, shutting down...");
  shutting_down_.store(true, std::memory_order_release);
  if (runtime_ && runtime_->kernel_state()) {
    runtime_->kernel_state()->TerminateTitle();
  }
  // Hard-exit rather than run subsystem teardown, which can deadlock on a host
  // lock still held by a straggler TerminateTitle left running. Flush (not
  // ShutdownLogging, which frees loggers a straggler may still use); the OS
  // reclaims the rest.
  REXLOG_INFO("Title terminated; hard-exiting process.");
  rex::FlushLogging();
  std::_Exit(0);
}

bool ReXApp::OnCloseRequested(ui::UIEvent& e) {
  (void)e;
  return OnWindowCloseRequested();
}

void ReXApp::OnResize(ui::UISetupEvent& e) {
  (void)e;
  if (!window_) {
    return;
  }
  OnWindowPixelSizeChanged(window_->GetActualPhysicalWidth(), window_->GetActualPhysicalHeight());
  OnWindowResized(window_->GetActualLogicalWidth(), window_->GetActualLogicalHeight());
}

void ReXApp::OnDpiChanged(ui::UISetupEvent& e) {
  (void)e;
  if (!window_) {
    return;
  }
  OnDpiScaleChanged(float(window_->GetDpi()) / float(window_->GetMediumDpi()));
}

void ReXApp::SetGuestPaused(bool paused) {
  if (guest_paused_ == paused || !runtime_) {
    return;
  }
  auto* kernel_state = runtime_->kernel_state();
  if (!kernel_state) {
    return;
  }
  guest_paused_ = paused;

  // pause_safe_order (default on; task #17 in perf-notes/agent12-io-memory.md). The original
  // order below can deadlock: in test G (#23, perf-notes/agent11-kernel.md) the audio pause
  // waited on a worker stuck in a guest callback that needed the just-suspended guest threads.
  // The pause picks the path and its unpause follows it, so turning the cvar on or off while
  // the guest is paused cannot strand a thread.
  auto& safe_order = GetSafeOrderPause();
  if (paused ? REXCVAR_GET(pause_safe_order) : safe_order.active) {
    auto* audio = static_cast<rex::audio::AudioSystem*>(runtime_->audio_system());
    if (paused) {
      // Everything that can allocate, log, take a lock a guest thread may hold, or wait on
      // the audio workers (they run guest callbacks) happens while the guest still runs.
      // Audio first, so that a thread the guest creates while it waits is still in the list.
      if (audio) {
        audio->Pause();
      }
      safe_order.entries.clear();
      {
        auto threads = kernel_state->object_table()->GetObjectsByType<rex::system::XThread>();
        safe_order.entries.reserve(threads.size());
        for (auto& thread : threads) {
          if (thread && thread->is_guest_thread()) {
            safe_order.entries.push_back({std::move(thread), false});
          }
        }
      }  // the other references are dropped and the buffer freed here, before any suspension
      REXLOG_INFO("Guest suspended ({} threads)", safe_order.entries.size());
      safe_order.active = true;
      // From here until the unpause this thread allocates, frees and logs nothing.
      for (auto& entry : safe_order.entries) {
        entry.suspended = XSUCCEEDED(entry.thread->Suspend(nullptr));
      }
    } else {
      // Resume first, from the pause's own list: no allocation, no log line and no object
      // table lock until every thread it stopped runs again.
      size_t resumed = 0;
      for (auto& entry : safe_order.entries) {
        if (entry.suspended) {
          entry.thread->Resume(nullptr);
          ++resumed;
        }
      }
      safe_order.active = false;
      if (audio) {
        audio->Resume();
      }
      REXLOG_INFO("Guest resumed ({} threads)", resumed);
      safe_order.entries.clear();  // drop the references now that nothing is stopped
    }
    return;
  }

  // Only the guest's own threads. The host threads behind them - the GPU worker, the
  // audio backend - have to keep running, or nothing would be left to resume them.
  auto threads = kernel_state->object_table()->GetObjectsByType<rex::system::XThread>();
  for (auto& thread : threads) {
    if (!thread || !thread->is_guest_thread()) {
      continue;
    }
    if (paused) {
      thread->Suspend(nullptr);
    } else {
      thread->Resume(nullptr);
    }
  }

  if (auto* audio = static_cast<rex::audio::AudioSystem*>(runtime_->audio_system())) {
    if (paused) {
      audio->Pause();
    } else {
      audio->Resume();
    }
  }

  REXLOG_INFO("Guest {} ({} threads)", paused ? "suspended" : "resumed", threads.size());
}

void ReXApp::OnGotFocus(ui::UISetupEvent& e) {
  (void)e;
  // Always resume, even if the setting was turned off while the game sat suspended.
  SetGuestPaused(false);
  OnWindowFocusChanged(true);
}

void ReXApp::OnLostFocus(ui::UISetupEvent& e) {
  (void)e;
  if (REXCVAR_GET(pause_when_unfocused)) {
    SetGuestPaused(true);
  }
  OnWindowFocusChanged(false);
}

void ReXApp::OnMinimized(ui::UIEvent& e) {
  (void)e;
  OnWindowMinimized();
}

void ReXApp::OnRestored(ui::UIEvent& e) {
  (void)e;
  OnWindowRestored();
}

void ReXApp::OnDestroy() {
  // No more debug_pause_cycle_ms toggles: stop and join its thread first.
  StopDebugPauseCycle();

  // Notify subclass before cleanup
  OnShutdown();

  // Unregister overlay keybinds before destroying dialogs
  rex::ui::UnregisterBind("bind_debug_overlay");
  rex::ui::UnregisterBind("bind_console");
  rex::ui::UnregisterBind("bind_settings");
  rex::ui::UnregisterBind("bind_achievements");

  // ImGui cleanup (reverse of setup)
  if (achievement_notification_listener_ != 0) {
    if (runtime_ && runtime_->kernel_state()) {
      achievements().UnregisterCallback(achievement_notification_listener_);
    }
    achievement_notification_listener_ = 0;
  }
  achievement_notification_.reset();
  shader_compile_notice_.reset();
  achievements_overlay_.reset();
  settings_overlay_.reset();
  console_overlay_.reset();
  debug_overlay_.reset();
  if (imgui_drawer_) {
    imgui_drawer_->SetPresenterAndImmediateDrawer(nullptr, nullptr);
    imgui_drawer_.reset();
  }
  // immediate_drawer_ was already unlinked from imgui_drawer_ above. Detach it
  // from its presenter so SDK mode runs OnLeavePresenter() before disposal; in
  // detached mode the drawer never had a presenter, so SetPresenter(nullptr) is
  // a no-op.
  if (immediate_drawer_) {
    immediate_drawer_->SetPresenter(nullptr);
    immediate_drawer_.reset();
  }
  if (runtime_) {
    runtime_->set_display_window(nullptr);
    runtime_->set_imgui_drawer(nullptr);
  }
  // Window/runtime cleanup
  if (window_) {
    window_->SetPresenter(nullptr);
  }
  if (module_thread_.joinable()) {
    module_thread_.join();
  }
  if (window_) {
    window_->RemoveInputListener(this);
    window_->RemoveListener(this);
  }
  window_.reset();
  runtime_.reset();
}

void ReXApp::SetGuestFrameStats(ui::DebugOverlayDialog::FrameStatsProvider provider) {
  frame_stats_provider_ = provider;
  if (debug_overlay_) {
    debug_overlay_->SetStatsProvider(provider);
  }
}

}  // namespace rex
