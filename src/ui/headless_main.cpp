/**
 * @file        ui/headless_main.cpp
 * @brief       Headless entry point (no SDL, no window, no JNI)
 *
 * Replaces windowed_app_main_sdl.cpp when the host is configured with
 * REXGLUE_HEADLESS_MAIN (the default on Android, where SDL's video, audio and
 * gamepad subsystems need a JavaVM that a plain `adb shell` executable never
 * gets). The app's ReXApp subclass is created through the same
 * REX_DEFINE_APP creator and runs the same OnInitialize flow; rex_app.cpp,
 * compiled with REXGLUE_HEADLESS, skips the window, presenter and ImGui
 * overlays and uses the nop audio and input backends.
 *
 * The UI thread is this thread: a condition-variable loop that runs the
 * context's pending functions (LaunchModule is one of them) until the app
 * quits, which happens when the guest main thread exits. SIGINT/SIGTERM
 * hard-exit after flushing the log, like ReXApp::OnClosing does.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/platform.h>
#include <rex/ui/windowed_app.h>
#include <rex/ui/windowed_app_context.h>

#if XE_UI_WINDOWED_APPS_IN_LIBRARY
#error "headless_main.cpp needs GetWindowedAppCreator; build it with REXGLUE_HEADLESS"
#endif

namespace {

volatile std::sig_atomic_t g_quit_signal = 0;

void OnQuitSignal(int signal) {
  g_quit_signal = signal;
}

class HeadlessAppContext final : public rex::ui::WindowedAppContext {
 public:
  HeadlessAppContext() = default;
  ~HeadlessAppContext() override {
    // Same shutdown contract as the SDL context: drain before going away.
    ExecutePendingFunctionsFromUIThread();
  }

  void NotifyUILoopOfPendingFunctions() override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      pending_ = true;
    }
    cv_.notify_one();
  }

  void PlatformQuitFromUIThread() override {
    // Called on the UI thread itself, so the loop sees HasQuitFromUIThread()
    // on its next check; nothing to wake.
  }

  int RunMainMessageLoop() {
    while (!HasQuitFromUIThread()) {
      {
        std::unique_lock<std::mutex> lock(mutex_);
        // The timeout only bounds how long a signal goes unnoticed.
        cv_.wait_for(lock, std::chrono::milliseconds(100), [this] { return pending_; });
        pending_ = false;
      }
      if (g_quit_signal != 0) {
        int signal = g_quit_signal;
        REXLOG_INFO("Headless: signal {} received, hard-exiting.", signal);
        rex::FlushLogging();
        std::_Exit(128 + signal);
      }
      ExecutePendingFunctionsFromUIThread();
    }
    return EXIT_SUCCESS;
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool pending_ = false;
};

int RunHeadlessApp(int argc, char** argv) {
  auto remaining = rex::cvar::Init(argc, argv);
  rex::cvar::ApplyEnvironment();
  rex::InitLoggingEarly();

  std::signal(SIGINT, OnQuitSignal);
  std::signal(SIGTERM, OnQuitSignal);

  int result;
  {
    HeadlessAppContext app_context;
    std::unique_ptr<rex::ui::WindowedApp> app = rex::ui::GetWindowedAppCreator()(app_context);

    // Match remaining positional args to the app's expected options.
    const auto& option_names = app->GetPositionalOptions();
    std::map<std::string, std::string> parsed;
    size_t count = std::min(remaining.size(), option_names.size());
    for (size_t i = 0; i < count; ++i) {
      parsed[option_names[i]] = remaining[i];
    }
    app->SetParsedArguments(std::move(parsed));

    result = app->OnInitialize() ? app_context.RunMainMessageLoop() : EXIT_FAILURE;

    app->InvokeOnDestroy();
  }
  return result;
}

}  // namespace

int main(int argc, char* argv[]) {
  return RunHeadlessApp(argc, argv);
}
