# Lib-RemoteRender

Lib-RemoteRender brings interactive HuxerUI components into a host application or an IDE preview. The producing application mounts a `View` on its own application thread, publishes frames over a duplex connection, and handles input from the receiver. Each session mounts an independent component tree. The library also provides a windowless PNG snapshot runner.

## Showcase

![A remote skyline changes from sunset to night. The host narrows the viewport, switches the city lights off and on, then returns to daylight.](docs/showcase/harbor-lights.webp)

Drag the time slider in the [preview](examples/preview), toggle the city lights and choose **Narrow** to resize the same session.
The inspector tracks the frame dimensions, frame ID and input ID.

The recording uses a separate process to render the scene and shared memory to deliver frames.
The standalone preview runs both peers in one app and displays **Byte stream**.

## Installation

Use a HuxerUI SDK that provides `huxerui::Drawing` and build both peers against the same SDK revision. The mcpp manifests pin a HuxerUI 0.6.2 source revision. In a CMake application, load the SDK with `find_package(HuxerUI CONFIG REQUIRED)` and add one of the following calls after `huxerui_add_app()`. Replace `my_app` with your application target.

### Pin a tag

Set `LIB_REMOTE_RENDER_TAG` to an existing Lib-RemoteRender tag, such as a release tag.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::RemoteRender
    URL "https://github.com/HuxerUI/Lib-RemoteRender.git"
    TAG "${LIB_REMOTE_RENDER_TAG}"
)
```

### Pin a commit

Set `LIB_REMOTE_RENDER_COMMIT` to the full 40-character SHA of the revision you want to build.

```cmake
huxerui_use_library(my_app
    TARGET HuxerUI::RemoteRender
    URL "https://github.com/HuxerUI/Lib-RemoteRender.git"
    COMMIT "${LIB_REMOTE_RENDER_COMMIT}"
)
```

Include `<huxerui/remote_render.h>` for the core API and `<huxerui/remote_render_local.h>` for local transport and desktop preview. With mcpp, use `import RemoteRender;`. The public namespace is `huxerui::remote_render`.

## Quick start

Create a connected pair of `RenderStreams` endpoints. On the producing application's thread, attach a server and resolve each requested UTF-8 entry ID to a `ViewFactory`.

```cpp
#include <huxerui/huxerui.h>
#include <huxerui/remote_render.h>

#include <utility>

using namespace huxerui;
using namespace huxerui::remote_render;

RenderServer AttachPanelServer(RenderStreams streams) {
  return RenderServer::Attach(UseApplication(), [](std::string_view entry_id) -> ViewFactory {
    if (entry_id == "panel") return []() -> View { return Text("Rendered by the producer"); };
    return {};
  }, std::move(streams));
}
```

On the receiving application's thread, connect the other endpoint and open the entry. Use `RemoteView()` to embed the session in the host's UI.

```cpp
auto client = RenderClient::Connect(std::move(client_streams));
auto session = client.OpenSession("panel");
auto panel = RemoteView(session).With(Frame{.width = 320.0F, .height = 240.0F});
```

Keep the server and client alive for the lifetime of the session. `RemoteView` displays frames and forwards pointer, wheel, keyboard, and text input. To consume frames directly, subscribe with `RenderSession::Subscribe()` before returning control to the event loop and retain the returned `RenderSubscription` for as long as you need callbacks.

### Connect the peers

- **Same machine.** Create a single-peer `LocalRenderListener`, pass its `Address()` to the peer, and await `Accept()` on the listener side and `ConnectLocalRender(address)` on the peer. The listener uses a Unix socket on Apple and Linux-based platforms and a named pipe on Windows. Pass the complete `RenderStreams` value to preserve shared-frame support where available. POSIX integrations can also use `ConnectLocalRenderSocket()` or `AdoptRenderSocket()`.
- **Existing transport.** Construct a `RenderStreams` endpoint with an `AsyncInputStream` and an `AsyncOutputStream`. The transport must preserve byte order in each direction and report peer closure. Receivers outside HuxerUI can implement the wire format directly. [Byte protocol](docs/protocol.md)

### Configure the session

- `RemoteView` uses the host's measured content size and `RemoteViewOptions::pixel_scale` by default. Set `resize_to_fit` to `false` and supply a session viewport when you need a fixed layout size. Set `RenderOptions::resource_configuration` to override the mounted component's locale and resource density.
- Set `RenderOptions::live` to `false` for on-demand rendering. The session publishes an initial frame and responds to `RequestFrame()` and viewport changes.
- Custom receivers should pass the displayed frame's `viewport_revision` with pointer, wheel, and key events. `InputResult` reports dispatch and the consumed scroll delta. `RemoteViewOptions::remaining_scroll` can hand the remaining delta back to the host. The text bridge uses a bounded IME cache, and secure editors withhold surrounding text.

## Frame formats

Set `RenderOptions::preferred_format` when opening a session to request a frame format.

| Format | Behavior |
| --- | --- |
| `FrameFormat::Rgba8` | Default. Uses shared memory when both peers support it. The byte stream can send a full frame or a rectangular update against an acknowledged RGBA8 frame. A rejected shared mapping retries the same frame over the byte stream. |
| `FrameFormat::DrawingCommands` | Replays portable shapes, strokes, clips, transforms, and immutable raster images in the host Canvas. Text, arbitrary paths, effects, and other unsupported operations fall back to capture of the complete frame as RGBA8. |
| `FrameFormat::Png` | Produces lossless encoded frames for screenshots and image consumers. |

Inspect `RemoteFrameInfo::format` for the delivered format and `RemoteFrameInfo::transfer` for its transport. `RemoteFrame::ToBitmapAsync()` returns a bitmap for any supported format. The server reports an error if the SDK cannot capture the complete frame. The server keeps at most one frame per session awaiting acknowledgment, while control messages can pass between frame chunks.

## Examples

### Preview

Build the [Preview example](examples/preview) with the HuxerUI SDK and run `example_remote_render` to see an embedded remote view.

```sh
cmake -S examples/preview -B build/preview -DHUXERUI_HOME=/path/to/huxerui-sdk
cmake --build build/preview --target example_remote_render
```

The macOS, Linux, and Windows entry points also support windowless PNG snapshots and live IDE preview. To add these modes to your application, call `RunRenderPreview()` before `RunApplication()` and supply a resolver for your compiled entries.

```sh
example_remote_render --render-output preview.png --render-entry controls \
    --render-size 320x240 --render-scale 2
```

Use `--render-resources DIRECTORY` when the runner needs the compiled resource package. For live preview, have the IDE create a `LocalRenderListener`, launch the app with `--render-connect ADDRESS`, and attach a `RenderClient` to the accepted streams. The IDE selects the entry through `OpenSession()`.

### PluginKit worker

The [PluginKit example](examples/pluginkit) supplies an extension contract, a host, and an independently packaged worker. One PluginKit call passes the host's single-use listener address to the worker. The worker retains the render server and the host opens sessions over the resulting connection. Use the same shared HuxerUI SDK and build configuration for both. Close the render client and release the extension handle before shutting down the plugin manager.

## Tests

Build `tests/` with the same `HUXERUI_HOME` and run CTest on macOS, Linux, or Windows. The suite covers Canvas replay, shared-frame delivery, pixel fallback, and hosted input. Run `python3 tests/preview_connection.py PATH_TO_EXECUTABLE` against the built Preview example for the cross-process protocol regression.

## License

Lib-RemoteRender is available under the [MIT license](LICENSE).
