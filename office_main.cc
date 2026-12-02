// Copyright 2026 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "crOffice/office_window.h"
#include "crOffice/office_settings.h"
#include "crOffice/qwen_service.h"

#include <clocale>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <unistd.h>

#include "base/at_exit.h"
#include "base/allocator/partition_alloc_support.h"
#include "base/base_switches.h"
#include "base/check.h"
#include "base/command_line.h"
#include "base/debug/stack_trace.h"
#include "base/feature_list.h"
#include "base/i18n/icu_util.h"
#include "base/i18n/legacy_language_tag_helpers.h"
#include "base/i18n/rtl.h"
#include "base/functional/bind.h"
#include "base/functional/callback_helpers.h"
#include "base/logging.h"
#include "base/memory/discardable_memory_allocator.h"
#include "base/memory_coordinator/dummy_memory_consumer_registry.h"
#include "base/memory_coordinator/memory_consumer_registry.h"
#include "base/message_loop/message_pump_type.h"
#include "base/power_monitor/power_monitor.h"
#include "base/power_monitor/power_monitor_device_source.h"
#include "base/run_loop.h"
#include "base/synchronization/waitable_event.h"
#include "base/task/single_thread_task_executor.h"
#include "base/task/single_thread_task_runner.h"
#include "base/task/thread_pool/thread_pool_instance.h"
#include "base/threading/thread.h"
#include "base/time/time.h"
#include "build/build_config.h"
#include "components/discardable_memory/service/discardable_shared_memory_manager.h"
#include "libcr/viz_context_factory.h"
#include "mojo/public/cpp/bindings/binder_map.h"
#include "mojo/public/cpp/bindings/generic_pending_receiver.h"
#include "mojo/core/embedder/embedder.h"
#include "mojo/core/embedder/scoped_ipc_support.h"
#include "base/base_paths.h"
#include "base/files/file.h"
#include "base/files/file_path.h"
#include "base/files/file_util.h"
#include "base/files/memory_mapped_file.h"
#include "base/path_service.h"
#include "base/strings/string_util.h"
#include "ui/accessibility/ax_mode.h"
#include "ui/accessibility/platform/ax_platform.h"
#include "ui/base/ime/init/input_method_initializer.h"
#include "ui/base/l10n/l10n_util.h"
#include "ui/base/resource/resource_bundle.h"
#include "ui/base/resource/resource_scale_factor.h"
#include "ui/base/ui_base_paths.h"
#include "ui/display/screen.h"
#include "ui/gfx/font_util.h"
#include "ui/gl/gl_utils.h"
#include "ui/gl/init/gl_factory.h"
#include "ui/views/layout/layout_provider.h"
#include "ui/views/buildflags.h"
#include "ui/views/views_delegate.h"
#include "ui/views/widget/widget.h"

#include "ui/views/widget/desktop_aura/desktop_native_widget_aura.h"
#include "ui/views/widget/native_widget_aura.h"

#include "ui/linux/display_server_utils.h"
#include "ui/linux/linux_ui.h"
#include "ui/linux/linux_ui_delegate_stub.h"
#include "ui/linux/linux_ui_factory.h"

#include "ui/aura/env.h"
#include "ui/wm/core/wm_state.h"

#include "ui/views/widget/desktop_aura/desktop_screen.h"

#include "ui/ozone/public/gpu_platform_support_host.h"
#include "ui/ozone/public/ozone_platform.h"

namespace {

constexpr char kLangSwitch[] = "lang";
constexpr char kDefaultCrOfficeLocale[] = "en-US";

bool IsSupportedCrOfficeLocale(std::string_view locale) {
  constexpr std::string_view kSupportedLocales[] = {
      kDefaultCrOfficeLocale, "ja", "ko", "zh-CN", "zh-HK", "zh-TW", "ar", "fr",
      "fr-CA",             "ru",    "es",    "es-419", "pt-BR", "pt-PT",
  };
  for (std::string_view supported_locale : kSupportedLocales) {
    if (locale == supported_locale) {
      return true;
    }
  }
  return false;
}

std::string ResolveSupportedCrOfficeLocale(std::string_view locale) {
  if (locale.empty()) {
    return std::string();
  }

  const std::string canonical_locale = base::i18n::GetCanonicalLocale(locale);
  if (IsSupportedCrOfficeLocale(canonical_locale)) {
    return canonical_locale;
  }

  const std::string language =
      base::i18n::GetLanguageSubtagUsingLanguageTag(canonical_locale);
  if (language == "ja" || language == "ko") {
    return language;
  }
  if (base::EqualsCaseInsensitiveASCII(language, "zh")) {
    if (canonical_locale.find("HK") != std::string::npos) {
      return "zh-HK";
    }
    if (canonical_locale.find("TW") != std::string::npos ||
        canonical_locale.find("Hant") != std::string::npos) {
      return "zh-TW";
    }
    return "zh-CN";
  }
  if (base::EqualsCaseInsensitiveASCII(language, "es")) {
    return canonical_locale == "es" || canonical_locale == "es-ES" ? "es" : "es-419";
  }
  if (base::EqualsCaseInsensitiveASCII(language, "pt")) {
    if (canonical_locale.find("PT") != std::string::npos) {
      return "pt-PT";
    }
    return "pt-BR";
  }
  if (base::EqualsCaseInsensitiveASCII(language, "fr")) {
    if (canonical_locale.find("CA") != std::string::npos) {
      return "fr-CA";
    }
    return "fr";
  }
  if (base::EqualsCaseInsensitiveASCII(language, "ar")) {
    return "ar";
  }
  if (base::EqualsCaseInsensitiveASCII(language, "ru")) {
    return "ru";
  }

  return std::string();
}

std::string GetCrOfficeLocaleFromCommandLine(
    const base::CommandLine& command_line) {
  std::string requested_locale;
  if (command_line.HasSwitch(kLangSwitch)) {
    requested_locale = command_line.GetSwitchValueASCII(kLangSwitch);
    if (IsSupportedCrOfficeLocale(requested_locale)) {
      return requested_locale;
    }

    const std::string normalized_locale =
        ResolveSupportedCrOfficeLocale(requested_locale);
    if (IsSupportedCrOfficeLocale(normalized_locale)) {
      return normalized_locale;
    }

    LOG(WARNING) << "Unsupported CrOffice locale: " << requested_locale
                 << ", falling back to " << kDefaultCrOfficeLocale;
    return kDefaultCrOfficeLocale;
  }

  requested_locale = croffice::OfficeLanguage();
  if (IsSupportedCrOfficeLocale(requested_locale)) return requested_locale;
  requested_locale =
      ResolveSupportedCrOfficeLocale(base::i18n::GetConfiguredLocale());
  if (IsSupportedCrOfficeLocale(requested_locale)) {
    return requested_locale;
  }
  return kDefaultCrOfficeLocale;
}

class CrOfficeViewsDelegate : public views::ViewsDelegate {
 public:
  CrOfficeViewsDelegate() = default;
  CrOfficeViewsDelegate(const CrOfficeViewsDelegate&) = delete;
  CrOfficeViewsDelegate& operator=(const CrOfficeViewsDelegate&) = delete;
  ~CrOfficeViewsDelegate() override = default;

  void OnBeforeWidgetInit(
      views::Widget::InitParams* params,
      views::internal::NativeWidgetDelegate* delegate) override {
    if (params->native_widget) {
      return;
    }

    // Keep bubbles inside the existing Aura root. Menus and tooltips use
    // native popup widgets so capture works and tooltips can extend beyond
    // the window edges without being clipped.
    if (params->type != views::Widget::InitParams::TYPE_MENU &&
        params->type != views::Widget::InitParams::TYPE_TOOLTIP &&
        (params->parent || params->context)) {
      params->native_widget = new views::NativeWidgetAura(delegate);
    } else {
      params->native_widget = new views::DesktopNativeWidgetAura(delegate);
    }
  }

  std::string GetApplicationName() override { return "crOffice"; }
};

class CrOfficeAXPlatformDelegate : public ui::AXPlatform::Delegate {
 public:
  CrOfficeAXPlatformDelegate() = default;
  CrOfficeAXPlatformDelegate(const CrOfficeAXPlatformDelegate&) = delete;
  CrOfficeAXPlatformDelegate& operator=(const CrOfficeAXPlatformDelegate&) = delete;
  ~CrOfficeAXPlatformDelegate() override = default;

  ui::AXMode GetAccessibilityMode() override { return ui::AXMode(); }
};

base::FilePath GetCrOfficeAssetsDir() {
  base::FilePath assets_dir;
  CHECK(base::PathService::Get(base::DIR_ASSETS, &assets_dir));
  return assets_dir;
}

void InitCrOfficeResourceBundle(const std::string& locale) {
  const base::FilePath assets_dir = GetCrOfficeAssetsDir();
  const base::FilePath resources_pack =
      assets_dir.AppendASCII("croffice_resources.pak");
  base::FilePath initial_locale_pack = resources_pack;
  if (locale != "en-US") {
    const base::FilePath localized_pack =
        assets_dir.AppendASCII("croffice_resources_" + locale + ".pak");
    if (base::PathExists(localized_pack)) {
      initial_locale_pack = localized_pack;
    }
  }
  LOG(INFO) << "crOffice resource packs: assets=" << assets_dir
            << " locale=" << locale << " selected=" << initial_locale_pack;
  base::File pack_file(initial_locale_pack,
                       base::File::FLAG_OPEN | base::File::FLAG_READ);
  CHECK(pack_file.IsValid())
      << "Unable to open resource pack: " << initial_locale_pack
      << " error=" << pack_file.error_details();
  ui::ResourceBundle::InitSharedInstanceWithPakFileRegion(
      std::move(pack_file),
      base::MemoryMappedFile::Region::kWholeFile);
}

void LoadCrOfficeAdditionalResources(const std::string& locale) {
  const base::FilePath assets_dir = GetCrOfficeAssetsDir();
  if (locale != "en-US") {
    const base::FilePath localized_pack =
        assets_dir.AppendASCII("croffice_resources_" + locale + ".pak");
    if (base::PathExists(localized_pack)) {
      ui::ResourceBundle::GetSharedInstance()
          .LoadAdditionalLocaleDataWithPakFileRegion(
              base::File(assets_dir.AppendASCII("croffice_resources.pak"),
                         base::File::FLAG_OPEN | base::File::FLAG_READ),
              base::MemoryMappedFile::Region::kWholeFile);
    }
  }
  ui::ResourceBundle::GetSharedInstance().AddDataPackFromPath(
      assets_dir.AppendASCII("croffice_resources.pak"), ui::k100Percent);
  const base::FilePath resources_200 =
      assets_dir.AppendASCII("croffice_resources_200_percent.pak");
  if (base::PathExists(resources_200)) {
    ui::ResourceBundle::GetSharedInstance().AddDataPackFromPath(
        resources_200, ui::k200Percent);
  }
}

class CrOfficeOzoneGpuConnection {
 public:
  CrOfficeOzoneGpuConnection() = default;
  CrOfficeOzoneGpuConnection(const CrOfficeOzoneGpuConnection&) = delete;
  CrOfficeOzoneGpuConnection& operator=(const CrOfficeOzoneGpuConnection&) = delete;
  ~CrOfficeOzoneGpuConnection() = default;

  void Initialize() {
    ui::OzonePlatform::GetInstance()->AddInterfaces(&binders_);
    ui::OzonePlatform::GetInstance()->GetGpuPlatformSupportHost()
        ->OnGpuServiceLaunched(
            1,
            base::BindRepeating(&CrOfficeOzoneGpuConnection::BindInterface,
                                base::Unretained(this)),
            base::DoNothing());
  }

 private:
  void BindInterface(const std::string& interface_name,
                     mojo::ScopedMessagePipeHandle pipe) {
    mojo::GenericPendingReceiver receiver(interface_name, std::move(pipe));
    CHECK(binders_.TryBind(&receiver))
        << "Unable to find mojo interface " << interface_name;
  }

  mojo::BinderMap binders_;
};

void InitializeOzoneGpu(base::WaitableEvent* done) {
  ui::OzonePlatform::InitParams ozone_params;
  ozone_params.single_process = true;
  ui::OzonePlatform::InitializeForGPU(ozone_params);
  done->Signal();
}

int CrOfficeMain() {
  base::CommandLine* command_line = base::CommandLine::ForCurrentProcess();
  base::debug::EnableInProcessStackDumping();
  command_line->AppendSwitch("single-process");
  // This standalone process does not run ContentMain's allocator setup.
  auto* partition_alloc = base::allocator::PartitionAllocSupport::Get();
  const std::string process_type = command_line->GetSwitchValueASCII("type");
  partition_alloc->ReconfigureEarlyish(process_type);
  base::FeatureList::InitInstance(
      command_line->GetSwitchValueASCII(switches::kEnableFeatures),
      command_line->GetSwitchValueASCII(switches::kDisableFeatures));
  partition_alloc->ReconfigureAfterFeatureListInit(process_type);

  base::SingleThreadTaskExecutor main_task_executor(base::MessagePumpType::UI);
  base::ThreadPoolInstance::CreateAndStartWithDefaultParams("croffice");
  base::ScopedClosureRunner thread_pool_shutdown(base::BindOnce([] {
    base::ThreadPoolInstance::Get()->Shutdown();
  }));
  partition_alloc->ReconfigureAfterTaskRunnerInit(process_type);
  auto discardable_memory_manager =
      std::make_unique<discardable_memory::DiscardableSharedMemoryManager>();
  base::DiscardableMemoryAllocator::SetInstance(
      discardable_memory_manager.get());
  base::ScopedClosureRunner reset_discardable_memory_allocator(
      base::BindOnce([] {
        base::DiscardableMemoryAllocator::SetInstance(nullptr);
      }));
  base::Thread mojo_thread("CrOfficeMojoThread");
  CHECK(mojo_thread.StartWithOptions(
      base::Thread::Options(base::MessagePumpType::IO, 0)));
  mojo::core::ScopedIPCSupport ipc_support(
      mojo_thread.task_runner(),
      mojo::core::ScopedIPCSupport::ShutdownPolicy::CLEAN);

  ui::SetOzonePlatformForLinuxIfNeeded(*command_line);
  ui::OzonePlatform::PreSandboxStartup();
  ui::OzonePlatform::InitParams ozone_params;
  ozone_params.single_process = true;
  ui::OzonePlatform::InitializeForUI(ozone_params);
  base::Thread ozone_gpu_thread("CrOfficeOzoneGpuThread");
  base::Thread::Options ozone_gpu_thread_options;
  ozone_gpu_thread_options.message_pump_type = base::MessagePumpType::UI;
  CHECK(ozone_gpu_thread.StartWithOptions(
      std::move(ozone_gpu_thread_options)));
  base::WaitableEvent ozone_gpu_initialized(
      base::WaitableEvent::ResetPolicy::AUTOMATIC,
      base::WaitableEvent::InitialState::NOT_SIGNALED);
  ozone_gpu_thread.task_runner()->PostTask(
      FROM_HERE, base::BindOnce(&InitializeOzoneGpu, &ozone_gpu_initialized));
  ozone_gpu_initialized.Wait();
  ui::OzonePlatform::GetInstance()->PostCreateMainMessageLoop(
      base::DoNothing(), base::SingleThreadTaskRunner::GetCurrentDefault());
  CrOfficeOzoneGpuConnection ozone_gpu_connection;
  ozone_gpu_connection.Initialize();

  gl::init::InitializeGLOneOff(/*gpu_preference=*/gl::GpuPreference::kDefault);

  std::unique_ptr<ui::LinuxUiDelegateStub> fallback_delegate;
  if (!ui::LinuxUiDelegate::GetInstance()) {
    fallback_delegate = std::make_unique<ui::LinuxUiDelegateStub>();
  }
  ui::LinuxUi* previous_linux_ui =
      ui::LinuxUi::SetInstance(ui::GetDefaultLinuxUi());

  gfx::InitializeFonts();
  ui::InitializeInputMethod();
  base::PowerMonitor::GetInstance()->Initialize(
      std::make_unique<base::PowerMonitorDeviceSource>());

  std::unique_ptr<aura::Env> env = aura::Env::CreateInstance();
  libcr::VizContextFactory context_factory;
  env->set_context_factory(&context_factory);
  wm::WMState wm_state;

  std::unique_ptr<display::Screen> desktop_screen =
      views::CreateDesktopScreen();

  views::LayoutProvider layout_provider;
  CrOfficeAXPlatformDelegate ax_platform_delegate;
  ui::AXPlatform ax_platform(ax_platform_delegate);
  CrOfficeViewsDelegate views_delegate;

  croffice::ApplyOfficeTheme();
  croffice::RunOfficeWindow();
  croffice::ShutdownQwenService();

  // The last window quits from WindowClosing(). Drain deferred native widget
  // deletion while Views, input methods, Aura and Viz are still alive.
  base::RunLoop().RunUntilIdle();
  ui::LinuxUi::SetInstance(previous_linux_ui);
  ui::ShutdownInputMethod();

  env.reset();

  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  base::CommandLine::Init(argc, argv);
  // crOffice does not run ContentMain, so initialize the C library locale here.
  // FilePath's native multibyte conversions depend on LC_CTYPE on POSIX.
  std::setlocale(LC_ALL, "");
  std::setlocale(LC_NUMERIC, "C");
  base::AtExitManager at_exit;

  if (base::CommandLine::ForCurrentProcess()->HasSwitch(croffice::kAiServiceSwitch)) {
#if defined(ARCH_CPU_X86_64)
    // Replace only the service child, before Mojo adopts its inherited endpoint.
    // execv preserves the PID, the parent's process handle and the endpoint FD.
    base::FilePath directory;
    if (__builtin_cpu_supports("x86-64-v3") &&
        base::PathService::Get(base::DIR_EXE, &directory)) {
      const auto worker = directory.AppendASCII("croffice_qwen_v3");
      execv(worker.value().c_str(), argv);
      PLOG(WARNING) << "Could not start " << worker.value();
    }
#endif
    LOG(INFO) << "Qwen CPU backend: baseline";
    return croffice::RunQwenService();
  }

  // Keep the registry alive through resources, UI startup and shutdown.
  base::ScopedMemoryConsumerRegistry<base::DummyMemoryConsumerRegistry>
      memory_consumer_registry;
  mojo::core::Configuration mojo_configuration;
  mojo_configuration.is_broker_process = true;
  mojo::core::Init(mojo_configuration);
  base::i18n::InitializeICU();
  ui::RegisterPathProvider();
  const std::string actual_locale =
      GetCrOfficeLocaleFromCommandLine(
          *base::CommandLine::ForCurrentProcess());
  base::i18n::SetICUDefaultLocale(actual_locale);
  InitCrOfficeResourceBundle(actual_locale);
  LoadCrOfficeAdditionalResources(actual_locale);

  const int result = CrOfficeMain();
  ui::ResourceBundle::CleanupSharedInstance();
  return result;
}

