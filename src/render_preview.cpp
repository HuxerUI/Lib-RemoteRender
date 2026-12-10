#include "protocol.h"

#include <huxerui/remote_render_local.h>

#include <huxerui/file.h>

#include <cmath>
#include <condition_variable>
#include <iostream>
#include <locale>
#include <mutex>
#include <queue>
#include <sstream>

namespace huxerui::remote_render {
namespace {

struct PreviewOptions {
  std::string connect;
  std::string output;
  std::string entry_id = "default";
  std::optional<File> resource_directory;
  Size size{640, 480};
  float scale = 1;
};

class PreviewRuntime final : public Runtime, private PlatformResources {
public:
  explicit PreviewRuntime(std::optional<File> resources)
      : Runtime([this](auto work) {
          std::lock_guard lock(mutex_);
          pending_.push(std::move(work));
          ready_.notify_one();
        }), resource_directory_(std::move(resources)) {}

  ~PreviewRuntime() override {
    Retire();
  }

  void Run(const Application& application, Task<void> work) {
    InitializeApplication(application, std::nullopt);
    UseApplicationTaskScope().Launch(std::move(work));
    while (!stopped_) {
      std::function<void()> next;
      {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] { return !pending_.empty(); });
        next = std::move(pending_.front());
        pending_.pop();
      }
      next();
    }
  }

  void Stop() {
    if (IsInitialized()) RequestShutdown();
  }

private:
  PlatformResources* Resources() noexcept override {
    return resource_directory_ ? this : nullptr;
  }

  ResourceConfiguration Configuration() const override {
    return {};
  }

  std::optional<InputStream> OpenRead(std::string_view package_path) override {
    auto stream = resource_directory_->Resolve(package_path).OpenRead();
    if (stream.Succeeded()) return std::move(stream).Value();
    if (stream.Error().code == IoErrorCode::NotFound) return std::nullopt;
    throw std::runtime_error(stream.Error().message);
  }

  void OnRuntimeStopped() override {
    stopped_ = true;
  }

  std::optional<File> resource_directory_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::queue<std::function<void()>> pending_;
  bool stopped_ = false;
};

float ParseNumber(std::string_view text) {
  float result = 0;
  std::istringstream input{std::string(text)};
  input.imbue(std::locale::classic());
  if (!(input >> result) || !input.eof() || !std::isfinite(result) || result <= 0) {
    throw std::invalid_argument("Invalid positive render dimension or scale");
  }
  return result;
}

PreviewOptions ParseOptions(int argc, char* const* argv) {
  PreviewOptions options;
  for (int index = 1; index < argc; index += 2) {
    if (index + 1 == argc) throw std::invalid_argument("Missing render option value");
    const std::string_view name(argv[index]);
    const std::string_view value(argv[index + 1]);
    if (name == "--render-connect") {
      options.connect = value;
    } else if (name == "--render-output") {
      options.output = value;
    } else if (name == "--render-entry") {
      options.entry_id = value;
    } else if (name == "--render-size") {
      const auto separator = value.find('x');
      if (separator == value.npos) throw std::invalid_argument("Render size must be WIDTHxHEIGHT");
      options.size = {ParseNumber(value.substr(0, separator)), ParseNumber(value.substr(separator + 1))};
    } else if (name == "--render-scale") {
      options.scale = ParseNumber(value);
    } else if (name == "--render-resources") {
      options.resource_directory.emplace(value);
    } else {
      throw std::invalid_argument("Unknown render option");
    }
  }
  if (options.connect.empty() == options.output.empty()) {
    throw std::invalid_argument("Select either --render-connect or --render-output");
  }
  return options;
}

Task<void> StartPreview(PreviewRuntime& runtime, PreviewOptions options, RenderServer::EntryResolver entry_resolver,
                       std::optional<RenderServer>& server, int& exit_code) {
  try {
    if (!options.connect.empty()) {
      auto streams = co_await ConnectLocalRender(std::move(options.connect));
      server.emplace(RenderServer::Attach(UseApplication(), std::move(entry_resolver), std::move(streams),
                                          [&runtime] { runtime.Stop(); }));
      co_return;
    }

    if (!detail::ValidViewport(options.size, options.scale)) {
      throw std::invalid_argument("Preview viewport exceeds the render budget");
    }
    auto factory = entry_resolver(options.entry_id);
    if (!factory) throw std::invalid_argument("Preview entry is not registered");
    auto session = UseApplication().CreateOffscreenSession(std::move(factory), options.size);
    auto image = session.RenderBitmap(options.scale);
    if (!image.Succeeded()) throw std::runtime_error("Could not render the complete preview");
    if (!co_await image.Value().SaveAsync(File(options.output), ImageEncodeOptions{})) {
      throw std::runtime_error("Could not save the preview PNG");
    }
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    exit_code = 1;
  }
  runtime.Stop();
}

} // namespace

std::optional<int> RunRenderPreview(int argc, char* const* argv, const Application& application,
                                    RenderServer::EntryResolver entry_resolver) {
  if (argc < 2 || !std::string_view(argv[1]).starts_with("--render-")) return std::nullopt;
  try {
    auto options = ParseOptions(argc, argv);
    PreviewRuntime runtime(std::move(options.resource_directory));
    std::optional<RenderServer> server;
    int exit_code = 0;
    runtime.Run(application, StartPreview(runtime, std::move(options), std::move(entry_resolver), server, exit_code));
    server.reset();
    return exit_code;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

} // namespace huxerui::remote_render
