# Remote rendering through a PluginKit worker

The host publishes the contract from `include/huxerui/remote_render_extension.h`. The worker is built independently against the published SDK. Both sides use the example's integration helpers in `include/huxerui/remote_render_pluginkit.h`. Use the same shared HuxerUI SDK and build configuration for both.

```sh
cmake -S examples/pluginkit/host -B build/plugin-host -DCMAKE_BUILD_TYPE=Debug \
    -DHUXERUI_HOME=/path/to/huxerui-sdk -DPLUGIN_KIT_SOURCE=/path/to/Lib-PluginKit
cmake --build build/plugin-host

cmake -S examples/pluginkit/worker -B build/plugin-worker -DCMAKE_BUILD_TYPE=Debug \
    -DHUXERUI_HOME=/path/to/huxerui-sdk -DPLUGIN_SDK="$PWD/build/plugin-host/sdk"
cmake --build build/plugin-worker
```

Run the host against a fresh writable profile directory. It installs the sample package, starts the PluginKit worker, forwards a pointer press and release to its button, and saves the updated frame as a PNG.

```sh
build/plugin-host/remoterender_plugin_host "$(mktemp -d)" \
    build/plugin-host/hpk-worker build/plugin-worker/packages/remoterender-worker/Debug plugin-preview.png
```

The host's only managed render call connects the worker to a private listener. The host passes the listener's `RenderStreams` to `RenderClient::Connect()`. The worker passes the streams from its end to `RenderServer::Attach()` and supplies an `EntryResolver` that maps `"default"` to the sample panel. The host prints `shared-memory RGBA8` when the updated frame arrives through shared memory, or `byte-stream RGBA8` when it arrives through the byte stream. The package releases the render server when PluginKit destroys its extension instance.

On SDKs where the system header defines `sigemptyset` as a macro, build with a PluginKit revision that calls it without a namespace qualifier. The call is in the macOS worker process adapter.
