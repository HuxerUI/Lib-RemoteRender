#include "app.h"
#include "preview_streams.h"

#include <huxerui/huxerui.h>
#include <huxerui/remote_render_local.h>

#include <stdexcept>

#if defined(__APPLE__) || defined(__linux__) || defined(__ANDROID__)
#include <sys/socket.h>
#endif

using namespace huxerui;
using namespace huxerui::remote_render;

namespace {

[[huxerui::composable]]
View PreviewControls() {
  auto count = UseState(0);
  auto text = UseState(TextEditingValue::FromText("Edit in the remote component"));
  return Column{
      Text("Remote controls").With(FontSize(22.0F)),
      Text(count).With(FontSize(28.0F)),
      Button("Increment").OnClick([count] { count += 1; }),
      TextField(text).On<TextFieldEvents::Changed>([text](TextEditingValue value) {
        text = std::move(value);
      }),
  }.With(Padding(24.0F), Spacing(16.0F));
}

View PreviewDrawing() {
  return Canvas([](PaintContext& paint, Size size) {
    paint.DrawRect({0, 0, size.width, size.height}, Color::Rgb(25, 40, 59));
    paint.DrawCircle({size.width / 2, size.height / 2}, 24, Color::Rgb(109, 196, 175));
  }).With(Frame{.width = 320.0F, .height = 240.0F});
}

struct EmbeddedPreview {
  std::optional<RenderServer> server;
  std::optional<RenderClient> client;
};

/// Opens the transport used by the embedded preview on this platform.
/// @return The server and client stream endpoints, in that order.
std::pair<RenderStreams, RenderStreams> OpenPreviewStreams() {
#if defined(__APPLE__) || defined(__linux__) || defined(__ANDROID__)
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) != 0) {
    throw std::runtime_error("Could not open the preview connection");
  }
  return {AdoptRenderSocket(sockets[0]), AdoptRenderSocket(sockets[1])};
#else
  return preview::MakePreviewByteStreams();
#endif
}

[[huxerui::composable]]
View Embedded() {
  const std::shared_ptr<EmbeddedPreview> preview = UseState(std::make_shared<EmbeddedPreview>());
  auto session = UseState(RenderSession{});
  auto status = UseState(std::string{"Opening preview"});
  const float pixel_scale = UseService<Resources>()->Configuration().display_scale;

  Lifecycle([preview, session, status, pixel_scale] {
    try {
      auto [server_streams, client_streams] = OpenPreviewStreams();
      preview->server.emplace(RenderServer::Attach(UseApplication(), ResolvePreviewEntry, std::move(server_streams)));
      preview->client.emplace(RenderClient::Connect(std::move(client_streams)));
      session = preview->client->OpenSession("default", {.viewport = {.pixel_scale = pixel_scale}});
      status = std::string{"Remote component"};
    } catch (const std::exception& error) {
      status = std::string(error.what());
    }
    return [preview] {
      preview->client.reset();
      preview->server.reset();
    };
  });

  return Column{
      Text(status).With(FontSize(18.0F)),
      RemoteView(session, {.pixel_scale = pixel_scale}).With(Grow()),
  }.With(Padding(16.0F), Spacing(12.0F), CrossAlign(CrossAxisAlignment::Stretch));
}

View App() {
  return Embedded();
}

} // namespace

ViewFactory ResolvePreviewEntry(std::string_view entry_id) {
  if (entry_id == "default" || entry_id == "controls") return PreviewControls;
  if (entry_id == "drawing") return PreviewDrawing;
  return {};
}

const Application application{
    App,
    {
        .window = {
            .title = "RemoteRender Preview",
            .initial_size = {540.0F, 440.0F},
        },
        .show_debug_overlay = false,
    },
};
