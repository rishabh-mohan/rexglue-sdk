/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <rex/audio/flags.h>
#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/audio/sdl/sdl_audio_system.h>
#include <rex/logging.h>

REXCVAR_DEFINE_BOOL(audio_null_driver, false, "Audio",
                    "agent17 test: use the Android NullAudioDriver (M18 patch 20) instead of SDL");

namespace rex::audio::nop {
AudioDriver* CreateNullAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore);
}  // namespace rex::audio::nop

namespace rex::audio::sdl {

std::unique_ptr<AudioSystem> SDLAudioSystem::Create(
    runtime::FunctionDispatcher* function_dispatcher) {
  return std::make_unique<SDLAudioSystem>(function_dispatcher);
}

SDLAudioSystem::SDLAudioSystem(runtime::FunctionDispatcher* function_dispatcher)
    : AudioSystem(function_dispatcher) {}

SDLAudioSystem::~SDLAudioSystem() {}

void SDLAudioSystem::Initialize() {
  AudioSystem::Initialize();
}

X_STATUS SDLAudioSystem::CreateDriver([[maybe_unused]] size_t index,
                                      rex::thread::Semaphore* semaphore, AudioDriver** out_driver) {
  assert_not_null(out_driver);
  if (REXCVAR_GET(audio_null_driver)) {
    REXAPU_INFO("audio_null_driver: NullAudioDriver for client {}", index);
    *out_driver = rex::audio::nop::CreateNullAudioDriver(memory_, semaphore);
    return X_STATUS_SUCCESS;
  }
  auto driver = new SDLAudioDriver(memory_, semaphore);
  if (!driver->Initialize()) {
    driver->Shutdown();
    delete driver;
    return X_STATUS_UNSUCCESSFUL;
  }

  *out_driver = driver;
  return X_STATUS_SUCCESS;
}

void SDLAudioSystem::DestroyDriver(AudioDriver* driver) {
  assert_not_null(driver);
  auto sdldriver = dynamic_cast<SDLAudioDriver*>(driver);
  if (!sdldriver) {
    delete driver;  // NullAudioDriver (audio_null_driver)
    return;
  }
  sdldriver->Shutdown();
  delete sdldriver;
}

}  // namespace rex::audio::sdl
