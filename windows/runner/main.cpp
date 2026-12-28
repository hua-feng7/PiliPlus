#include <flutter/dart_project.h>
#include <flutter/flutter_view_controller.h>
#include <windows.h>
#include <timeapi.h>

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

#include "app_links/app_links_plugin_c_api.h"
#include "flutter_window.h"
#include "utils.h"

int APIENTRY wWinMain(_In_ HINSTANCE instance, _In_opt_ HINSTANCE prev,
                      _In_ wchar_t *command_line, _In_ int show_command) {
  if (SendAppLinkToInstance()) {
    return EXIT_SUCCESS;
  }

  // Disable Windows 11 EcoQoS timer resolution throttling so 144Hz frame
  // pacing timers keep 1ms precision on battery-powered ARM64 tablets.
  PROCESS_POWER_THROTTLING_STATE power_throttling = {};
  power_throttling.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  power_throttling.ControlMask =
      PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
  power_throttling.StateMask = 0;
  ::SetProcessInformation(::GetCurrentProcess(), ProcessPowerThrottling,
                          &power_throttling, sizeof(power_throttling));
  const bool timer_period_enabled = (::timeBeginPeriod(1) == TIMERR_NOERROR);

  // Attach to console when present (e.g., 'flutter run') or create a
  // new console when running with a debugger.
  if (!::AttachConsole(ATTACH_PARENT_PROCESS) && ::IsDebuggerPresent()) {
    CreateAndAttachConsole();
  }

  // Initialize COM, so that it is available for use in the library and/or
  // plugins.
  ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

  flutter::DartProject project(L"data");
  project.set_gpu_preference(flutter::GpuPreference::HighPerformancePreference);

  std::vector<std::string> command_line_arguments =
      GetCommandLineArguments();

  // Keep Impeller disabled by default for media_kit DXGI texture compatibility
  // (see flutter/flutter#188635, #191050, #191069), while allowing runtime
  // opt-in/out via env var or CLI flag for testing without rebuilding.
  auto is_truthy_env = [](const wchar_t* name) {
    wchar_t value[16] = {};
    DWORD len = ::GetEnvironmentVariableW(name, value, 16);
    if (len == 0 || len >= 16) {
      return false;
    }
    return _wcsicmp(value, L"1") == 0 || _wcsicmp(value, L"true") == 0;
  };
  bool merged_ui_thread = is_truthy_env(L"PILIPLUS_MERGED_UI_THREAD");
  for (const auto& arg : command_line_arguments) {
    if (arg == "--merged-ui-thread") {
      merged_ui_thread = true;
    } else if (arg == "--separate-ui-thread") {
      merged_ui_thread = false;
    }
  }
  project.set_ui_thread_policy(
      merged_ui_thread ? flutter::UIThreadPolicy::RunOnPlatformThread
                       : flutter::UIThreadPolicy::RunOnSeparateThread);
  bool enable_impeller = false;
  if (is_truthy_env(L"PILIPLUS_ENABLE_IMPELLER")) {
    enable_impeller = true;
  }
  if (is_truthy_env(L"PILIPLUS_DISABLE_IMPELLER")) {
    enable_impeller = false;
  }
  for (const auto& arg : command_line_arguments) {
    if (arg == "--enable-impeller") {
      enable_impeller = true;
    } else if (arg == "--disable-impeller") {
      enable_impeller = false;
    }
  }
  project.set_impeller_switch(enable_impeller
                                  ? flutter::ImpellerSwitch::Enabled
                                  : flutter::ImpellerSwitch::Disabled);

  project.set_dart_entrypoint_arguments(std::move(command_line_arguments));

  FlutterWindow window(project);
  Win32Window::Point origin(10, 10);
  Win32Window::Size size(1280, 720);
  if (!window.Create(L"piliplus", origin, size)) {
    if (timer_period_enabled) {
      ::timeEndPeriod(1);
    }
    ::CoUninitialize();
    return EXIT_FAILURE;
  }
  window.SetQuitOnClose(true);

  ::MSG msg;
  while (::GetMessage(&msg, nullptr, 0, 0)) {
    ::TranslateMessage(&msg);
    ::DispatchMessage(&msg);
  }

  if (timer_period_enabled) {
    ::timeEndPeriod(1);
  }
  ::CoUninitialize();
  return EXIT_SUCCESS;
}
