/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2013 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/audio/flags.h>
#include <rex/audio/nop/nop_audio_system.h>

#ifdef __ANDROID__
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

#include <rex/audio/audio_driver.h>
#endif

namespace rex::audio::nop {

#ifdef __ANDROID__
namespace {

// Headless null output: discards frames but hands the client semaphore back at
// the real-time rate, like a device would. Without a driver RegisterClient
// fails, the guest's XAudio2 init tears down half-built objects and hits a
// pure virtual call (R6025 -> KeBugCheck).
class NullAudioDriver final : public AudioDriver {
 public:
  NullAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
      : AudioDriver(memory), semaphore_(semaphore), thread_([this] { Run(); }) {}

  ~NullAudioDriver() override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      running_ = false;
    }
    cv_.notify_all();
    thread_.join();
  }

  void SubmitFrame(uint32_t /*samples_ptr*/) override {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++pending_;
    }
    cv_.notify_one();
  }

 private:
  // 256 samples per channel at 48 kHz.
  static constexpr std::chrono::microseconds kFramePeriod{5333};

  void Run() {
    auto next = std::chrono::steady_clock::now();
    std::unique_lock<std::mutex> lock(mutex_);
    while (running_) {
      cv_.wait(lock, [this] { return !running_ || pending_ > 0; });
      if (!running_) {
        break;
      }
      auto now = std::chrono::steady_clock::now();
      if (next < now) {
        next = now;  // no burst after an idle gap
      }
      next += kFramePeriod;
      if (cv_.wait_until(lock, next, [this] { return !running_; })) {
        break;
      }
      --pending_;
      lock.unlock();
      semaphore_->Release(1, nullptr);
      lock.lock();
    }
  }

  rex::thread::Semaphore* semaphore_;
  std::mutex mutex_;
  std::condition_variable cv_;
  bool running_ = true;
  uint32_t pending_ = 0;
  std::thread thread_;  // last: starts after the members above are built
};

}  // namespace
#endif  // __ANDROID__

std::unique_ptr<AudioSystem> NopAudioSystem::Create(
    runtime::FunctionDispatcher* function_dispatcher) {
  return std::make_unique<NopAudioSystem>(function_dispatcher);
}

NopAudioSystem::NopAudioSystem(runtime::FunctionDispatcher* function_dispatcher)
    : AudioSystem(function_dispatcher) {}

NopAudioSystem::~NopAudioSystem() = default;

#ifdef __ANDROID__
X_STATUS NopAudioSystem::CreateDriver(size_t /*index*/, rex::thread::Semaphore* semaphore,
                                      AudioDriver** out_driver) {
  assert_not_null(out_driver);
  *out_driver = new NullAudioDriver(memory(), semaphore);
  return X_STATUS_SUCCESS;
}

void NopAudioSystem::DestroyDriver(AudioDriver* driver) {
  delete driver;
}
#else
X_STATUS NopAudioSystem::CreateDriver(size_t /*index*/, rex::thread::Semaphore* /*semaphore*/,
                                      AudioDriver** /*out_driver*/) {
  return X_STATUS_NOT_IMPLEMENTED;
}

void NopAudioSystem::DestroyDriver(AudioDriver* driver) {
  (void)driver;
  assert_always();
}
#endif  // __ANDROID__

}  // namespace rex::audio::nop
