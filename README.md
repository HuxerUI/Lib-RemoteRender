# Lib-RemoteRender

Lib-RemoteRender mounts an ordinary HuxerUI `View` on the producing application's thread. The client can use the same session for an IDE preview, a snapshot, or a `RemoteView` embedded in a HuxerUI host.

Use `<huxerui/remote_render.h>` with `HuxerUI::RemoteRender`, or `import RemoteRender;` with mcpp. The public namespace is `huxerui::remote_render`. Build both peers against the public HuxerUI 0.5.5 SDK. PluginKit's desktop host and worker package use the matching **shared** SDK.

Pass an established `RenderStreams` to `RenderClient::Connect()` on the side that opens sessions and receives frames. Pass the server's `RenderStreams` to `RenderServer::Attach()` on the side that mounts components and publishes frames.

For caller-provided asynchronous streams, build `RenderStreams{.input = std::move(input), .output = std::move(output)}`. For the built-in local transport, create a `LocalRenderListener`, deliver its address to the peer, and use `Accept()` at the listener and `ConnectLocalRender()` at the peer. The listener creates a Unix socket on Unix platforms and a named pipe on Windows. Pass the complete `RenderStreams` to preserve the shared-frame capability where available. `ConnectLocalRenderSocket()` and `AdoptRenderSocket()` are available for Unix socket integrations.

Call `OpenSession(entry_id, options)` to select the component by its stable UTF-8 entry ID. The server's `RenderServer::EntryResolver` maps that ID to a `ViewFactory`. One connection can open sessions for different IDs, and each successful open mounts an independent component tree.

Set `RenderOptions::resource_configuration` to override locale and resource density for the mounted component. When `RemoteView` updates the session viewport, it uses the host's measured content size and `RemoteViewOptions::pixel_scale`. For a fixed viewport, set `resize_to_fit` to false and supply the viewport through the session.

## Preview

Build the example with CMake and the HuxerUI SDK.

```sh
cmake -S examples/preview -B build/preview -DHUXERUI_HOME=/path/to/huxerui-sdk
cmake --build build/preview --target example_remote_render
```

Run the built executable normally to view the embedded example. On macOS the executable is `example_remote_render.app/Contents/MacOS/example_remote_render`, on Linux it is `example_remote_render`, and on Windows it is `example_remote_render.exe`. The Windows example connects its embedded client and server with in-process `RenderStreams`.

The macOS, Linux, and Windows entry points also support windowless snapshots and live IDE preview.

```sh
example_remote_render --render-output preview.png --render-entry controls \
    --render-size 320x240 --render-scale 2
```

A project adds these options to its desktop entry point by including `<huxerui/remote_render_local.h>`, calling `RunRenderPreview()` before `RunApplication()`, and supplying an `EntryResolver` for its compiled components. For a static snapshot, `--render-entry` supplies the entry ID. Use `--render-resources DIRECTORY` to give the windowless runner the build's compiled resource package. For live preview, create a private `LocalRenderListener`, start the executable with `--render-connect ADDRESS` using the value of `Address()`, and pass the listener's accepted `RenderStreams` to `RenderClient::Connect()`. The IDE owns incremental build, diagnostics, process replacement, and the listener. See the [byte protocol](docs/protocol.md) for a receiver outside HuxerUI.

## PluginKit

The example host publishes `examples/pluginkit/include/huxerui/remote_render_extension.h` with `hpk_add_sdk()`, registers `RenderExtensions`, and opens the selected extension with PluginKit. The worker implements `RenderExtension` using `WorkerRenderExtension` from the same example include directory and supplies an `EntryResolver` for factories compiled into the package. The resolver can capture the activation's `PluginContext::Resources()` when the component needs package-local resources.

`ConnectPluginRender()` uses one managed call to give the worker a one-use, private listener address. The host and worker pass `RenderStreams` to the same client and server APIs used by other consumers. An integration with its own duplex IPC can supply those streams directly. The worker retains its `RenderServer` on the extension instance. The host retains its PluginKit extension handle and `RenderClient` for the displayed session. Close the client and release the extension handle before closing the plugin manager. Worker exit closes the render connection and retires client sessions. Each activation uses a fresh channel.

The [PluginKit example](examples/pluginkit) contains the host and independently packaged worker.

## Frame and interaction contracts

- Set `RenderOptions::preferred_format` to `DrawingCommands` for direct playback in the host's `RemoteView` Canvas. It supports solid rectangles, circles, line and arc strokes, uniform rounded borders and clips, transforms, and immutable raster images. Prepared text, arbitrary paths, unsupported paints and effects, and group opacity trigger RGBA8 capture of the complete frame. The producer reports an error when the SDK cannot capture all required content. Read `RemoteFrameInfo::format` for the actual format or await `RemoteFrame::ToBitmapAsync()` to obtain a bitmap.
- Real-time RGBA8 uses a reusable shared allocation when both peers negotiate it. Desktop Unix sockets transfer the allocation's descriptor. On Windows, the named pipe carries the identifier of a read-only view of the producer's file mapping. The receiver copies the pixels before acknowledging the frame. Without a shared mapping, `FrameTransfer::ByteStream` carries a full frame or a rectangular update against the acknowledged RGBA8 baseline. A rejected mapping retries the same captured frame in full. Use PNG for static screenshots or request `FrameFormat::Png` explicitly.
- The server issues at most one outstanding frame per session. Control messages can pass between frame chunks. Resize, visibility, and teardown keep control and input ordered.
- `RemoteView` maps the displayed rectangle to producer logical coordinates and can return unconsumed wheel movement to the host. Custom receivers can forward input through `SendPointerEvent()`, `SendScrollEvent()`, and `SendKeyEvent()` using the displayed frame's viewport revision. The producer checks it against the current published viewport. The text bridge relays edits through `SendTextInputCommands()` and uses a bounded application-thread cache for immediate IME queries. Secure editors withhold surrounding text.

Run the cross-process preview regression with `python3 tests/preview_connection.py PATH_TO_EXECUTABLE`. On macOS, Linux, or Windows, build the tests in `tests/` with the same `HUXERUI_HOME` CMake setting and run CTest for direct Canvas playback, shared-frame delivery, and pixel fallback.
