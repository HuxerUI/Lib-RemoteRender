#include <huxerui/huxerui.h>
#include <huxerui/remote_render_local.h>

#include "../examples/preview/src/preview_streams.h"
#include "shared_frames.h"
#include "text_mirror.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <queue>
#include <stdexcept>
#include <vector>

#if !defined(_WIN32)
#include <sys/socket.h>
#endif

namespace {

using namespace huxerui;
using namespace huxerui::remote_render;

constexpr Size viewport{64, 48};
constexpr Color background = Color::Rgb(25, 40, 59);

class TestRuntime final : public Runtime {
public:
  TestRuntime() : Runtime([this](auto work) {
    std::lock_guard guard(mutex_);
    work_.push(std::move(work));
    ready_.notify_one();
  }) {}

  ~TestRuntime() override {
    Retire();
  }

  void Run(const Application& application, Task<void> test) {
    InitializeApplication(application, std::nullopt);
    UseApplicationTaskScope().Launch(std::move(test));
    while (!stopped_) {
      std::function<void()> next;
      {
        std::unique_lock lock(mutex_);
        ready_.wait(lock, [this] { return !work_.empty(); });
        next = std::move(work_.front());
        work_.pop();
      }
      next();
    }
  }

private:
  void OnRuntimeStopped() override {
    stopped_ = true;
  }

  std::mutex mutex_;
  std::condition_variable ready_;
  std::queue<std::function<void()>> work_;
  bool stopped_ = false;
};

class SharedFrameFilter final : public huxerui::remote_render::detail::SharedFrameTransport {
public:
  explicit SharedFrameFilter(std::shared_ptr<SharedFrameTransport> transport) : transport_(std::move(transport)) {}

  Task<IoResult<void>> Write(Bytes bytes,
                             std::shared_ptr<const huxerui::remote_render::detail::SharedFrameHandle> handle) override {
    if (reject) {
#if defined(_WIN32)
      auto missing = handle->Id();
      missing.front() ^= std::byte{1};
      handle = std::make_shared<huxerui::remote_render::detail::SharedFrameHandle>(missing);
#else
      handle.reset();
#endif
    }
    return transport_->Write(std::move(bytes), std::move(handle));
  }

  std::shared_ptr<const huxerui::remote_render::detail::SharedFrameHandle> TakeReceivedHandle(
      std::span<const std::byte>& payload) override {
    return transport_->TakeReceivedHandle(payload);
  }

  bool reject = false;

private:
  std::shared_ptr<SharedFrameTransport> transport_;
};

class TestTextInput final : public PlatformTextInput {
public:
  void Start(TextInputSessionId id, const TextInputConfiguration&, const TextInputState&,
             const TextInputGeometry&) override {
    session_id = id;
  }

  void Update(TextInputSessionId, const TextInputState&, const TextInputGeometry&) override {}

  void Restart(TextInputSessionId id, const TextInputConfiguration& configuration, const TextInputState& state,
               const TextInputGeometry& geometry) override {
    Start(id, configuration, state, geometry);
  }

  void Stop(TextInputSessionId id) override {
    if (session_id == id) session_id = 0;
  }

  TextInputSessionId session_id = 0;
};

void Require(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

/// @return Connected server and client endpoints of the platform's shared-frame transport.
Task<std::pair<RenderStreams, RenderStreams>> OpenSharedStreams() {
#if defined(_WIN32)
  auto listener = LocalRenderListener::Create();
  auto server = co_await ConnectLocalRender(listener.Address());
  auto client = co_await listener.Accept();
  co_return std::pair(std::move(server), std::move(client));
#else
  int descriptors[2];
  Require(socketpair(AF_UNIX, SOCK_STREAM, 0, descriptors) == 0, "Could not open the render socket pair");
  co_return std::pair(AdoptRenderSocket(descriptors[0]), AdoptRenderSocket(descriptors[1]));
#endif
}

void CheckTextMirror() {
  huxerui::remote_render::detail::TextMirror mirror;
  const auto original = TextEditingValue::FromText("a\U0001F600z");
  Require(mirror.Reset(original), "The text mirror could not seed the authoritative value");
  Require(mirror.Context(1, 2, 1).text == "\U0001F600", "The UTF-16 query split a Unicode scalar");
  Require(mirror.Apply({
      {.kind = TextInputCommandKind::BeginComposition, .target = TextRange{1, 3}},
      {.kind = TextInputCommandKind::UpdateComposition, .text = "test"},
  }), "The text mirror could not apply a composition batch");
  Require(mirror.Value().text == "atestz", "The local preedit did not replace the complete scalar");
  Require(mirror.Apply({{.kind = TextInputCommandKind::CancelComposition}}) && mirror.Value() == original,
          "Composition cancellation did not restore the original value");
  Require(!mirror.Apply({
      {.kind = TextInputCommandKind::CommitText, .target = TextRange{2, 3}, .text = "broken"},
  }) && mirror.Value() == original, "An invalid UTF-16 edit changed the local value");
}

View Drawing() {
  const auto image = Bitmap::FromRgba8(1, 1, {std::byte{255}, std::byte{100}, std::byte{20}, std::byte{255}});
  return Canvas([image](PaintContext& paint, Size size) {
    paint.DrawRect({0, 0, size.width, size.height}, background);
    paint.PushClip({3, 4, 55, 40}, CornerRadii{4});
    paint.PushTransform({.translate_x = 1, .translate_y = 1});
    paint.DrawLine({5, 6}, {23, 15}, Color::White(), {.width = 2, .dash_pattern = {3, 2}});
    paint.DrawArc({39, 16}, 7, 0.2F, 3.5F, Color::White(), {.width = 2});
    paint.DrawBorder({8, 21, 15, 13}, Color::White(), {.width = 2}, CornerRadii{3});
    paint.DrawImage(image, {36, 25, 10, 10}, ImageSampling::Nearest);
    paint.PopTransform();
    paint.PopClip();
  }).With(Frame{.width = viewport.width, .height = viewport.height});
}

View AsymmetricDrawing() {
  return Canvas([](PaintContext& paint, Size size) {
    paint.DrawRect({0, 0, size.width, size.height}, background, CornerRadii::Top(8));
  }).With(Frame{.width = viewport.width, .height = viewport.height});
}

View PathDrawing() {
  return Canvas([](PaintContext& paint, Size size) {
    paint.DrawRect({0, 0, size.width, size.height}, background);
    paint.FillPath(Path::RoundedRect({5, 6, 15, 21}, CornerRadii{3}), Color::White());
  }).With(Frame{.width = viewport.width, .height = viewport.height});
}

template<class Command>
unsigned CountCommands(const RenderNode* node) {
  if (!node) return 0;
  const auto predicate = [](const PaintCommand& command) { return std::holds_alternative<Command>(command); };
  auto count = std::ranges::count_if(node->content.Commands(), predicate) +
      std::ranges::count_if(node->foreground.Commands(), predicate);
  for (const auto* child : node->children) count += CountCommands<Command>(child);
  return static_cast<unsigned>(count);
}

Task<void> CheckFrame(RenderClient& client, std::string entry_id, ViewFactory factory,
                      FrameFormat format, FrameTransfer transfer) {
  auto app = UseApplication();
  auto session = client.OpenSession(std::move(entry_id), {
      .viewport = {.size = viewport},
      .preferred_format = FrameFormat::DrawingCommands,
      .live = false,
      .text_input = false,
  });
  auto reference = app.CreateOffscreenSession(std::move(factory), viewport);
  const auto expected = reference.RenderBitmap(1);
  Require(expected.Succeeded(), "The reference scene could not be rasterized");
  auto host = app.CreateOffscreenSession([session] {
    return RemoteView(session, {.resize_to_fit = false}).With(Frame{.width = viewport.width, .height = viewport.height});
  }, viewport);

  for (unsigned attempt = 0; attempt < 200; ++attempt) {
    const auto frame = session.LatestFrame();
    const auto received = host.RenderBitmap(1);
    if (frame && received.Succeeded() && std::ranges::equal(expected->Pixels(), received->Pixels())) {
      Require(frame->info.format == format, "Unexpected frame representation");
      Require(frame->info.transfer == transfer, "Unexpected frame transport");
      host.WithFrame([vector = format == FrameFormat::DrawingCommands](const RenderFrame& rendered) {
        const auto* root = rendered.scene.root;
        Require(CountCommands<DrawLineCommand>(root) == static_cast<unsigned>(vector), "Line was not replayed");
        Require(CountCommands<DrawArcCommand>(root) == static_cast<unsigned>(vector), "Arc was not replayed");
        Require(CountCommands<DrawBorderCommand>(root) == static_cast<unsigned>(vector), "Border was not replayed");
        Require(CountCommands<DrawImageCommand>(root) == 1, "Unexpected number of Canvas image commands");
      });
      co_return;
    }
    co_await Delay(std::chrono::milliseconds(10));
  }
  throw std::runtime_error("The embedded output did not match the producer's bitmap");
}

Task<void> CheckInputAndScale(RenderClient& client, const unsigned& click_count) {
  auto session = client.OpenSession("button", {
      .viewport = {.size = viewport},
      .live = false,
      .text_input = false,
  });
  auto host = UseApplication().CreateOffscreenSession([session] {
    const float pixel_scale = UseService<Resources>()->Configuration().display_scale;
    return RemoteView(session, {.pixel_scale = pixel_scale}).With(Frame{.width = viewport.width, .height = viewport.height});
  }, viewport, ResourceConfiguration{.display_scale = 2.0F});

  std::shared_ptr<const RemoteFrame> frame;
  for (unsigned attempt = 0; attempt < 200; ++attempt) {
    Require(host.RenderBitmap(1).Succeeded(), "Could not render the host viewport");
    frame = session.LatestFrame();
    if (frame && frame->info.pixel_scale == 2) break;
    co_await Delay(std::chrono::milliseconds(10));
  }
  Require(frame && frame->info.viewport == viewport && frame->info.pixel_scale == 2 &&
          frame->info.pixel_width == 128 && frame->info.pixel_height == 96,
          "RemoteView did not publish its host size and requested pixel scale");

  std::vector<InputResult> results;
  auto subscription = session.Subscribe({.input_result = [&](InputResult result) { results.push_back(result); }});
  const auto revision = frame->info.viewport_revision;
  session.SetInputFocus(true);
  const std::array sequences{
      session.SendPointerEvent(revision, {.type = PointerEventType::Move, .pointer_id = 1, .position = {12, 12}}),
      session.SendScrollEvent(revision, {.position = {12, 12}, .delta_y = 6}),
      session.SendKeyEvent(revision, {.type = KeyEventType::Down, .key = Key::A}),
  };
  for (unsigned attempt = 0; attempt < 200 && results.size() < sequences.size(); ++attempt) {
    co_await Delay(std::chrono::milliseconds(10));
  }
  Require(results.size() == sequences.size(), "Did not receive all input results");
  for (std::size_t index = 0; index < sequences.size(); ++index) {
    Require(results[index].dispatched && sequences[index] && results[index].sequence == sequences[index],
            "An input event was rejected or acknowledged out of order");
  }

  host.SendPointerEvent({PointerEventType::Down, 2, {32, 24}, PointerDeviceKind::Mouse,
                         PointerButton::Primary, PointerButton::Primary});
  host.SendPointerEvent({PointerEventType::Up, 2, {32, 24}, PointerDeviceKind::Mouse, PointerButton::Primary});
  for (unsigned attempt = 0; attempt < 100 && click_count == 0; ++attempt) {
    co_await Delay(std::chrono::milliseconds(10));
  }
  Require(click_count == 1, "Clicking the hosted RemoteView did not activate the remote button");
}

Task<void> CheckHostedTextInput(RenderClient& client, const std::string& text) {
  auto session = client.OpenSession("editor", {.viewport = {.size = viewport}});
  auto host = UseApplication().CreateOffscreenSession([session] {
    return RemoteView(session, {.resize_to_fit = false}).With(Frame{.width = viewport.width, .height = viewport.height});
  }, viewport);
  auto platform = std::make_shared<TestTextInput>();
  host.SetPlatformTextInput(platform);
  bool displayed = false;
  for (unsigned attempt = 0; attempt < 100 && !displayed; ++attempt) {
    const auto image = host.RenderBitmap(1);
    Require(image.Succeeded(), "The host could not render the editor");
    displayed = std::ranges::any_of(image->Pixels(), [](std::byte value) { return value != std::byte{}; });
    if (displayed) break;
    co_await Delay(std::chrono::milliseconds(10));
  }
  Require(displayed, "The hosted RemoteView did not display the editor");
  host.SendPointerEvent({PointerEventType::Down, 3, {32, 24}, PointerDeviceKind::Mouse,
                         PointerButton::Primary, PointerButton::Primary});
  host.SendPointerEvent({PointerEventType::Up, 3, {32, 24}, PointerDeviceKind::Mouse, PointerButton::Primary});
  for (unsigned attempt = 0; attempt < 100 && !platform->session_id; ++attempt) {
    Require(host.RenderBitmap(1).Succeeded(), "The host could not refresh its text input session");
    co_await Delay(std::chrono::milliseconds(10));
  }
  Require(platform->session_id != 0, "Clicking the remote editor did not start host text input");
  Require(!host.SendKeyEvent({.type = KeyEventType::Down, .key = Key::A}),
          "RemoteView consumed a printable key before the platform could interpret it");

  const auto apply = [&](TextInputCommandKind kind, std::string value) {
    const auto result = host.SendTextInputCommands({
        .session_id = platform->session_id,
        .commands = {{.kind = kind, .text = std::move(value)}},
    });
    Require(result.result_code == TextInputResultCode::Ok, "The host rejected the platform text command");
  };
  apply(TextInputCommandKind::CommitText, "a");
  for (unsigned attempt = 0; attempt < 100 && text.empty(); ++attempt) {
    co_await Delay(std::chrono::milliseconds(10));
  }
  Require(text == "a", "The remote editor did not receive the platform text commit");

  apply(TextInputCommandKind::UpdateComposition, "ni");
  apply(TextInputCommandKind::CommitText, "\u4F60");
  for (unsigned attempt = 0; attempt < 100 && text != "a\u4F60"; ++attempt) {
    co_await Delay(std::chrono::milliseconds(10));
  }
  Require(text == "a\u4F60", "The remote editor did not receive the composition commit");
}

Task<void> CheckReplay(TestRuntime& runtime, int& result) {
  try {
    CheckTextMirror();
    auto [streams, receiving] = co_await OpenSharedStreams();
    Require(streams.shared_frames && receiving.shared_frames, "The local streams have no shared-frame capability");
    auto filter = std::make_shared<SharedFrameFilter>(streams.shared_frames);
    streams.shared_frames = filter;
    auto click_count = std::make_shared<unsigned>(0);
    auto text = std::make_shared<std::string>();
    const auto resolve = [click_count, text](std::string_view entry_id) -> ViewFactory {
      if (entry_id == "drawing") return Drawing;
      if (entry_id == "corners") return AsymmetricDrawing;
      if (entry_id == "path") return PathDrawing;
      if (entry_id == "button") {
        return [click_count] {
          return Button("Increment").With(Frame{.width = viewport.width, .height = viewport.height})
              .OnClick([click_count] { ++*click_count; });
        };
      }
      if (entry_id == "editor") {
        return [text] {
          return TextField(TextEditingValue::FromText(*text))
              .With(Frame{.width = viewport.width, .height = viewport.height}, Background(background))
              .On<TextFieldEvents::Changed>([text](TextEditingValue value) { *text = std::move(value.text); });
        };
      }
      return {};
    };
    auto server = RenderServer::Attach(UseApplication(), resolve, std::move(streams));
    auto client = RenderClient::Connect(std::move(receiving));
    co_await CheckFrame(client, "drawing", Drawing, FrameFormat::DrawingCommands, FrameTransfer::ByteStream);
    co_await CheckFrame(client, "corners", AsymmetricDrawing, FrameFormat::Rgba8, FrameTransfer::SharedMemory);
    co_await CheckFrame(client, "path", PathDrawing, FrameFormat::Rgba8, FrameTransfer::SharedMemory);
    filter->reject = true;
    co_await CheckFrame(client, "path", PathDrawing, FrameFormat::Rgba8, FrameTransfer::ByteStream);

    auto [server_streams, client_streams] = preview::MakePreviewByteStreams();
    auto embedded_server = RenderServer::Attach(UseApplication(), resolve, std::move(server_streams));
    auto embedded_client = RenderClient::Connect(std::move(client_streams));
    co_await CheckFrame(embedded_client, "path", PathDrawing, FrameFormat::Rgba8, FrameTransfer::ByteStream);
    co_await CheckInputAndScale(embedded_client, *click_count);
    co_await CheckHostedTextInput(embedded_client, *text);

    auto session = embedded_client.OpenSession("path", {.live = false});
    embedded_server.Close();
    for (unsigned attempt = 0; session.IsOpen() && attempt < 200; ++attempt) {
      co_await Delay(std::chrono::milliseconds(10));
    }
    Require(!session.IsOpen(), "Closing the embedded server did not retire the client session");
    result = 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
  }
  runtime.RequestShutdown();
}

View EmptyRoot() {
  return {};
}

} // namespace

int main() {
  const Application app(EmptyRoot);
  TestRuntime runtime;
  int result = 1;
  runtime.Run(app, CheckReplay(runtime, result));
  return result;
}
