#include "remote_render_extension.host.h"

#include <huxerui/pluginkit.h>
#include <huxerui/remote_render_pluginkit.h>

#include <algorithm>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <queue>

using namespace huxerui;
using namespace huxerui::pluginkit;
using namespace huxerui::remote_render;

namespace {

class HostRuntime final : public Runtime {
public:
  HostRuntime() : Runtime([this](auto work) {
    std::lock_guard lock(mutex_);
    pending_.push(std::move(work));
    ready_.notify_one();
  }) {}

  ~HostRuntime() override {
    Retire();
  }

  void Run(const Application& application, Task<void> task) {
    InitializeApplication(application, std::nullopt);
    UseApplicationTaskScope().Launch(std::move(task));
    while (!stopped_) {
      std::function<void()> work;
      {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] { return !pending_.empty(); });
        work = std::move(pending_.front());
        pending_.pop();
      }
      work();
    }
  }

private:
  void OnRuntimeStopped() override {
    stopped_ = true;
  }

  std::mutex mutex_;
  std::condition_variable ready_;
  std::queue<std::function<void()>> pending_;
  bool stopped_ = false;
};

Task<void> WaitForFrame(const std::shared_ptr<const RemoteFrame>& frame, const std::optional<RenderError>& error,
                       const bool& closed) {
  for (int attempt = 0; attempt < 200 && !frame && !error && !closed; ++attempt) {
    co_await Delay(std::chrono::milliseconds(25));
  }
  if (error) throw std::runtime_error(error->message);
  if (!frame) throw std::runtime_error("PluginKit worker did not publish a frame");
}

Task<Bitmap> RenderWorkerFrame(PluginManager& plugins) {
  auto extension = plugins.CreateExtension(RenderExtensions, "example.remoterender");
  auto client = co_await ConnectPluginRender(extension);
  auto session = client.OpenSession("default", {.live = false, .text_input = false});
  std::shared_ptr<const RemoteFrame> frame;
  std::optional<RenderError> error;
  bool closed = false;
  auto subscription = session.Subscribe({
      .frame = [&](auto next) { frame = std::move(next); },
      .error = [&](auto failure) { error = std::move(failure); },
      .closed = [&] { closed = true; },
  });
  co_await WaitForFrame(frame, error, closed);
  const auto original = frame;
  const auto viewport = original->info.viewport_revision;
  session.SendPointerEvent(viewport, {PointerEventType::Down, 1, {60, 40}, PointerDeviceKind::Mouse,
                                      PointerButton::Primary, PointerButton::Primary});
  session.SendPointerEvent(viewport, {PointerEventType::Up, 1, {60, 40}, PointerDeviceKind::Mouse,
                                      PointerButton::Primary});
  frame.reset();
  session.RequestFrame();
  co_await WaitForFrame(frame, error, closed);
  if (frame->info.id <= original->info.id || std::ranges::equal(frame->Data(), original->Data())) {
    throw std::runtime_error("The worker did not apply the pointer input");
  }
  if (frame->info.transfer == FrameTransfer::SharedMemory) std::cout << "shared-memory RGBA8\n";
  else std::cout << "byte-stream RGBA8\n";
  co_return co_await frame->ToBitmapAsync();
}

Task<void> Inspect(HostRuntime& runtime, File profile, File worker, File package, File png, int& status) {
  try {
    PluginManager plugins(std::move(profile), RuntimeDesc::Executable(std::move(worker)),
                          UseApplicationTaskScope());
    plugins.RegisterExtensionPoint(RenderExtensions);
    co_await plugins.ApplyPendingChanges();
    auto metadata = PluginManager::InspectPackage(package);
    if (plugins.ListPlugins().empty()) {
      plugins.InstallPackage(package, metadata.digest, {.mode = ExecutionMode::WorkerProcess});
    }
    std::exception_ptr render_failure;
    try {
      auto bitmap = co_await RenderWorkerFrame(plugins);
      if (!co_await bitmap.SaveAsync(std::move(png), ImageEncodeOptions{})) {
        throw std::runtime_error("Could not save the worker frame");
      }
      status = 0;
    } catch (...) {
      render_failure = std::current_exception();
    }
    co_await plugins.Shutdown();
    if (render_failure) std::rethrow_exception(render_failure);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    status = 1;
  }
  runtime.RequestShutdown();
}

View EmptyRoot() {
  return {};
}

} // namespace

int main(int argc, char** argv) {
  if (argc != 5) {
    std::cerr << "Usage: remoterender_plugin_host PROFILE HPK_WORKER PLUGIN_PACKAGE OUTPUT.png\n";
    return 2;
  }
  try {
    const Application application(EmptyRoot);
    HostRuntime runtime;
    int status = 1;
    runtime.Run(application, Inspect(runtime, File(argv[1]), File(argv[2]), File(argv[3]), File(argv[4]), status));
    return status;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
