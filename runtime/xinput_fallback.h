// XInput fallback (runtime/xinput_fallback.c): an Xbox controller XInput reports but SDL doesn't list (a streaming
// host's virtual one) played through an SDL virtual gamepad. Windows only; a no-op elsewhere.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

void xinput_fallback_start(void);  // its thread, once (later calls do nothing)

#ifdef __cplusplus
}
#endif
