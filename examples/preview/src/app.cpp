#include "app.h"
#include "preview_streams.h"

#include <huxerui/huxerui.h>
#include <huxerui/remote_render_local.h>

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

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

Color Blend(Color a, Color b, float t) {
  return {std::lerp(a.red, b.red, t), std::lerp(a.green, b.green, t), std::lerp(a.blue, b.blue, t)};
}

void DrawHarbor(PaintContext& paint, Size size, float hour, bool lights) {
  const float w = size.width;
  const float h = size.height;
  if (w <= 0 || h <= 0) return;
  const float horizon = h * 0.76F;
  const float dusk = std::clamp((hour - 12) / 6, 0.0F, 1.0F);
  const float night = std::clamp((hour - 18) / 3, 0.0F, 1.0F);
  const auto sky = Blend(Blend(Color::Rgb(33, 145, 224), Color::Rgb(99, 78, 183), dusk),
                         Color::Rgb(13, 21, 66), night);
  const auto glow = Blend(Blend(Color::Rgb(201, 248, 248), Color::Rgb(255, 121, 91), dusk),
                          Color::Rgb(60, 81, 177), night);
  const auto rim = Blend(Blend(Color::Rgb(246, 254, 250), Color::Rgb(255, 214, 132), dusk),
                         Color::Rgb(210, 118, 180), night);
  const auto deep = Blend(Color::Rgb(24, 82, 126), Color::Rgb(12, 20, 58), std::min(1.0F, dusk * .65F + night));
  const auto water = Blend(sky, deep, .62F);
  paint.DrawRect({0, 0, w, horizon + 1}, LinearGradient{
      .start = {0, 0}, .end = {0, 1}, .stops = {{0, sky}, {.7F, glow}, {1, rim}}});
  paint.DrawRect({0, horizon, w, h - horizon}, LinearGradient{
      .start = {0, 0}, .end = {0, 1}, .stops = {{0, Blend(glow, water, .35F)}, {1, water}}});

  for (int i = 0; i < 64; ++i) {
    paint.DrawCircle({w * (i * 37 % 101) / 101, h * (i * 57 % 43) / 100},
                     i % 5 ? .75F : 1.25F, Color::Rgb(255, 250, 230, night * .88F));
  }
  const float x = w * (.53F + (hour - 12) * .028F);
  const float y = h * (.2F + (hour - 12) * (hour - 12) * .008F);
  const float radius = std::min(w, h) * .12F;
  paint.PushClip({0, 0, w, horizon});
  paint.DrawCircle({x, y}, radius * 1.45F, Color::Rgb(255, 244, 207, .13F));
  paint.DrawCircle({x, y}, radius, Color::Rgb(255, 246, 204));
  paint.PopClip();
  if (night > 0) {
    paint.DrawCircle({w * .24F, h * (.52F - night * .31F)}, radius * .57F, Color::Rgb(245, 247, 255, night));
  }

  for (int layer = 0; layer < 3; ++layer) {
    const int buildings = 38 - layer * 10;
    const float step = w / buildings;
    const Color facade = Blend(glow, deep, .38F + layer * .31F);
    for (int i = 0; i < buildings; ++i) {
      const int seed = (i * i * 17 + i * 37 + layer * 67) % 97;
      const float left = i * step;
      const float profile = std::sin(left / w * 5);
      const float height = h * (.06F + seed * .00185F + .16F * profile * profile);
      const float top = horizon - height;
      paint.DrawRect({left, top, step + .5F, height}, facade);
      paint.DrawRect({left, top, step * .22F, height}, Blend(facade, rim, .13F));
      if (seed % 4 == 0) {
        paint.DrawRect({left + step * .18F, top - 6, step * .6F, 6}, facade);
      }
      if (!lights || layer == 0) continue;
      for (int row = 0; top + row * 9 + 10 < horizon; ++row) {
        for (int col = 0; col < 3; ++col) {
          if ((seed + row * 31 + col * 17) % 11 < 6) continue;
          paint.DrawRect({left + step * (.29F + col * .21F), top + 6 + row * 9, step * .11F, 3},
                         Color::Rgb(255, 225, 152, .22F + .65F * dusk));
        }
      }
    }
  }

  const float tower = w * .35F;
  paint.DrawRect({tower - 2, .11F * h, 4, .65F * h}, deep);
  paint.DrawRect({tower - 7, .24F * h, 14, .52F * h}, deep);
  paint.DrawRect({tower - 16, .31F * h, 32, .45F * h}, deep);
  for (int i = 0; i < 3; ++i) {
    paint.DrawRect({tower - 12 + 10.0F * i, .33F * h, 3, .40F * h}, lights ? rim : water);
  }
  const float water_height = h - horizon;
  for (int row = 0; row < 18; ++row) {
    const float t = row / 18.0F;
    const float shift = std::sin(row * 2.3F) * (1 + t * 6);
    const float length = (1 - t) * w * .046F;
    paint.DrawRect({tower + shift - length / 2, horizon + t * water_height, length, 2},
                   Color::Rgb(255, 185, 149, lights ? .67F * (1 - t) : 0.0F));
  }
  for (int i = 0; i < 155; ++i) {
    const float offset = (i * 29 % 157) / 157.0F;
    const float left = w * ((i * i * 17 + i * 53) % 199) / 199.0F;
    const auto color = lights && i % 5 == 0 ? rim : Blend(water, glow, .62F);
    paint.DrawRect({left, horizon + offset * water_height, w * (.005F + offset * .018F), 1.2F}, color);
  }
}

[[huxerui::composable]]
View Skyline() {
  const auto time = UseState(18.0F);
  const auto lights = UseState(true);
  const bool compact = UseViewportClass() == ViewportClass::Compact;
  const int minutes = static_cast<int>(std::round(time.Get() * 60));
  const auto clock = std::to_string(minutes / 60) + (minutes % 60 < 10 ? ":0" : ":") + std::to_string(minutes % 60);
  const auto& colors = UseTheme().colors;
  return Column{
      Canvas([hour = time.Get(), lit = lights.Get()](PaintContext& paint, Size size) {
        DrawHarbor(paint, size, hour, lit);
      }).With(Grow(), ClipChildren{}),
      Column{
          Row{
              Text("Harbor lights", TextRole::Title),
              Spacer(),
              Text(clock).Style({Font::Monospace(18), colors.primary}),
          }.With(CrossAlign(CrossAxisAlignment::Center)),
          Slider(time).Range(12.0F, 22.0F).Step(.1F).OnChanged([time](float next) { time = next; }),
          Row{
              Text("Time of day", TextRole::Label).With(Foreground(colors.on_surface_variant)),
              Spacer(),
              Switch("Lights", lights).OnChanged([lights](bool next) { lights = next; }),
          }.With(CrossAlign(CrossAxisAlignment::Center)),
      }.With(Spacing(6), Padding(EdgeInsets::Symmetric(compact ? 20.0F : 26.0F, 16.0F)),
             CrossAlign(CrossAxisAlignment::Stretch)),
  }.With(CrossAlign(CrossAxisAlignment::Stretch), Background(colors.surface));
}

struct EmbeddedPreview {
  std::optional<RenderServer> server;
  std::optional<RenderClient> client;
  RenderSubscription subscription;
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
View Metric(std::string name, std::string value) {
  const auto& colors = UseTheme().colors;
  return Row{
      Text(std::move(name)).Style({Font::System(14), colors.on_surface_variant}),
      Spacer(),
      Text(std::move(value)).Style({Font::Monospace(14), colors.on_surface}),
  }.With(CrossAlign(CrossAxisAlignment::Center));
}

[[huxerui::composable]]
View Embedded() {
  const std::shared_ptr<EmbeddedPreview> preview = UseState(std::make_shared<EmbeddedPreview>());
  const auto session = UseState(RenderSession{});
  const auto status = UseState(std::string{"Connecting"});
  const auto frame = UseState(RemoteFrameInfo{});
  const auto input = UseState(std::uint64_t{0});
  const auto width = UseState(std::size_t{0});
  const float pixel_scale = UseService<Resources>()->Configuration().display_scale;

  Lifecycle([preview, session, status, frame, input, pixel_scale] {
    try {
      auto [server_streams, client_streams] = OpenPreviewStreams();
      preview->server.emplace(RenderServer::Attach(UseApplication(), ResolvePreviewEntry, std::move(server_streams)));
      preview->client.emplace(RenderClient::Connect(std::move(client_streams)));
      session = preview->client->OpenSession("skyline", {.viewport = {.pixel_scale = pixel_scale}});
      preview->subscription = session->Subscribe({
          .frame = [frame, status](auto next) {
            frame = next->info;
            if (status.Get() != "Live") status = std::string{"Live"};
          },
          .input_result = [input](InputResult result) {
            if (result.dispatched) input = result.sequence;
          },
          .error = [status](RenderError error) { status = error.message; },
          .closed = [status] { status = std::string{"Disconnected"}; },
      });
    } catch (const std::exception& error) {
      status = std::string(error.what());
    }
    return [preview] {
      preview->subscription = {};
      preview->client.reset();
      preview->server.reset();
    };
  });

  const bool stacked = UseViewportClass() != ViewportClass::Expanded;
  const bool narrow = !stacked && width == 1;
  const auto& colors = UseTheme().colors;
  const bool live = status.Get() == "Live";
  const auto pixels = std::to_string(frame->pixel_width) + " × " + std::to_string(frame->pixel_height);
  const auto transfer = frame->transfer == FrameTransfer::SharedMemory ? "Shared memory" : "Byte stream";
  View header = Row{
      Text("Remote preview").Style({Font::System(23).WithWeight(FontWeight::SemiBold), colors.on_surface}),
      Spacer(),
      Text(status.Get()).Style({Font::System(14).WithWeight(FontWeight::SemiBold),
                                live ? Color::Rgb(9, 121, 85) : colors.on_surface_variant})
          .With(Background(live ? Color::Rgb(213, 248, 230) : colors.surface_container),
                CornerRadius(18), Padding(EdgeInsets::Symmetric(16, 6))),
  }.With(CrossAlign(CrossAxisAlignment::Center));
  View inspector = Column{
      Text("Session", TextRole::Title),
      Metric("Entry", "skyline"),
      Metric("Transport", frame->id ? transfer : "-"),
      Divider(),
      Text("Viewport", TextRole::Title),
      stacked ? View{} : SegmentedButton({"Fill", "Narrow"}, width)
          .OnChanged([width](std::size_t next) { width = next; }),
      Metric("Pixels", frame->id ? pixels : "-"),
      Divider(),
      Text("Activity", TextRole::Title),
      Metric("Frame ID", std::to_string(frame->id)),
      Metric("Input ID", std::to_string(input.Get())),
  }.With(Spacing(17), CrossAlign(CrossAxisAlignment::Stretch), Padding(22),
         Background(colors.surface), CornerRadius(16), Border{.color = colors.surface_container_highest});
  View surface = RemoteView(session, {.pixel_scale = pixel_scale}).With(CornerRadius(16), ClipChildren{});
  View panel = Row{
      narrow ? Spacer() : View{},
      narrow ? std::move(surface).With(Frame{.width = 328.0F}) : std::move(surface).With(Grow()),
      narrow ? Spacer() : View{},
  }.With(CrossAlign(CrossAxisAlignment::Stretch));

  View body = stacked ?
      View(Column{std::move(panel).With(Frame{.height = 390.0F}), inspector}
          .With(Spacing(16), CrossAlign(CrossAxisAlignment::Stretch))) :
      View(Row{std::move(inspector).With(Frame{.width = 264.0F}), std::move(panel).With(Grow())}
          .With(Spacing(18), Frame{.height = 452.0F}, CrossAlign(CrossAxisAlignment::Stretch)));
  return Column{
      header,
      ScrollView(body).With(Grow(), ScrollBar{}),
  }.With(Padding(stacked ? 14.0F : 22.0F), Spacing(18), CrossAlign(CrossAxisAlignment::Stretch),
         Background(colors.background));
}

View App() {
  return Embedded();
}

} // namespace

ViewFactory ResolvePreviewEntry(std::string_view entry_id) {
  if (entry_id == "default" || entry_id == "controls") return PreviewControls;
  if (entry_id == "skyline") return Skyline;
  if (entry_id == "drawing") return PreviewDrawing;
  return {};
}

const Application application{
    App,
    {
        .window = {
            .title = "RemoteRender Preview",
            .initial_size = {944.0F, 552.0F},
        },
        .show_debug_overlay = false,
    },
};
