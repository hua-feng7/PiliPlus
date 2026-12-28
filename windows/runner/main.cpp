#include <flutter/dart_project.h>
#include <flutter/flutter_view_controller.h>
#include <algorithm>
#include <windows.h>
#include <dxgi1_2.h>
#include <timeapi.h>

#ifndef PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION
#define PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION 0x4
#endif

#include "app_links/app_links_plugin_c_api.h"
#include "flutter_window.h"
#include "utils.h"

namespace {

using CreateSwapChainForHwndFn = HRESULT(STDMETHODCALLTYPE*)(
    IDXGIFactory2*,
    IUnknown*,
    HWND,
    const DXGI_SWAP_CHAIN_DESC1*,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*,
    IDXGIOutput*,
    IDXGISwapChain1**);

CreateSwapChainForHwndFn g_orig_create_swap_chain_for_hwnd = nullptr;

// Flutter's statically linked ANGLE requests legacy BitBlt swap chains
// (BufferCount=1, DXGI_SWAP_EFFECT_SEQUENTIAL) on non-DirectComposition HWNDs.
// On Adreno 740 WoA (adreno740_d3d11umd.dll), BitBlt Present() stalls ~35-38ms
// at 3048x2032 (~26 FPS max). Upgrading to FLIP_SEQUENTIAL unlocks 120/144Hz.
HRESULT STDMETHODCALLTYPE HookedCreateSwapChainForHwnd(
    IDXGIFactory2* self,
    IUnknown* pDevice,
    HWND hWnd,
    const DXGI_SWAP_CHAIN_DESC1* pDesc,
    const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* pFullscreenDesc,
    IDXGIOutput* pRestrictToOutput,
    IDXGISwapChain1** ppSwapChain) {
  if (pDesc != nullptr && pDesc->SampleDesc.Count <= 1 &&
      (pDesc->SwapEffect == DXGI_SWAP_EFFECT_DISCARD ||
       pDesc->SwapEffect == DXGI_SWAP_EFFECT_SEQUENTIAL)) {
    DXGI_SWAP_CHAIN_DESC1 upgraded = *pDesc;
    upgraded.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    upgraded.BufferCount = std::max<UINT>(upgraded.BufferCount, 2U);
    HRESULT hr = g_orig_create_swap_chain_for_hwnd(
        self, pDevice, hWnd, &upgraded, pFullscreenDesc, pRestrictToOutput,
        ppSwapChain);
    if (SUCCEEDED(hr)) {
      return hr;
    }
  }
  return g_orig_create_swap_chain_for_hwnd(self, pDevice, hWnd, pDesc,
                                            pFullscreenDesc, pRestrictToOutput,
                                            ppSwapChain);
}

void InstallDxgiFlipSwapChainHook() {
  IDXGIFactory2* factory = nullptr;
  if (FAILED(::CreateDXGIFactory1(__uuidof(IDXGIFactory2),
                                  reinterpret_cast<void**>(&factory))) ||
      factory == nullptr) {
    return;
  }
  void** vtable = *reinterpret_cast<void***>(factory);
  constexpr size_t kCreateSwapChainForHwndSlot = 15;
  if (vtable[kCreateSwapChainForHwndSlot] !=
      reinterpret_cast<void*>(&HookedCreateSwapChainForHwnd)) {
    DWORD old_protect = 0;
    if (::VirtualProtect(&vtable[kCreateSwapChainForHwndSlot], sizeof(void*),
                         PAGE_READWRITE, &old_protect)) {
      g_orig_create_swap_chain_for_hwnd =
          reinterpret_cast<CreateSwapChainForHwndFn>(
              vtable[kCreateSwapChainForHwndSlot]);
      vtable[kCreateSwapChainForHwndSlot] =
          reinterpret_cast<void*>(&HookedCreateSwapChainForHwnd);
      ::VirtualProtect(&vtable[kCreateSwapChainForHwndSlot], sizeof(void*),
                       old_protect, &old_protect);
    }
  }
  factory->Release();
}

}  // namespace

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
  bool disable_dxgi_flip_upgrade =
      is_truthy_env(L"PILIPLUS_DISABLE_DXGI_FLIP_UPGRADE");
  for (const auto& arg : command_line_arguments) {
    if (arg == "--disable-dxgi-flip-upgrade") {
      disable_dxgi_flip_upgrade = true;
    } else if (arg == "--enable-dxgi-flip-upgrade") {
      disable_dxgi_flip_upgrade = false;
    }
  }
  if (!disable_dxgi_flip_upgrade) {
    InstallDxgiFlipSwapChainHook();
  }

  // Keep Flutter 3.47.9's default UIThreadPolicy for stability (forcing
  // RunOnSeparateThread crashed coremessaging.dll on exit/window init), while
  // allowing runtime overrides for testing.
  flutter::UIThreadPolicy ui_thread_policy = flutter::UIThreadPolicy::Default;
  if (is_truthy_env(L"PILIPLUS_SEPARATE_UI_THREAD")) {
    ui_thread_policy = flutter::UIThreadPolicy::RunOnSeparateThread;
  }
  if (is_truthy_env(L"PILIPLUS_MERGED_UI_THREAD")) {
    ui_thread_policy = flutter::UIThreadPolicy::RunOnPlatformThread;
  }
  for (const auto& arg : command_line_arguments) {
    if (arg == "--separate-ui-thread") {
      ui_thread_policy = flutter::UIThreadPolicy::RunOnSeparateThread;
    } else if (arg == "--merged-ui-thread") {
      ui_thread_policy = flutter::UIThreadPolicy::RunOnPlatformThread;
    }
  }
  project.set_ui_thread_policy(ui_thread_policy);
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
