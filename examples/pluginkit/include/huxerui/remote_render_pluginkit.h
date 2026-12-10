#pragma once

/// @file
/// @brief Connects PluginKit activations to standalone render channels.

#include <huxerui/remote_render_extension.h>
#include <huxerui/remote_render_local.h>

#include <stdexcept>

namespace huxerui::remote_render {

#if defined(_WIN32) || defined(__APPLE__) || defined(__linux__) || defined(__ANDROID__)

/// @brief Owns the render server for an instantiated PluginKit extension.
///
/// Embed this base in a PluginKit binding factory. Releasing the bound instance closes the channel and cancels
/// its mounted sessions on the worker's application thread.
class WorkerRenderExtension : public RenderExtension {
public:
  /// @param entry_resolver Entry resolver retained during the lifetime of the extension.
  explicit WorkerRenderExtension(RenderServer::EntryResolver entry_resolver)
      : entry_resolver_(std::move(entry_resolver)) {}

  /// @param address Local listener address supplied by the host's render-channel bootstrap.
  /// @return A lazy task completing after the worker attaches the connected RenderStreams to its server.
  /// @throws std::invalid_argument If the listener address is empty or invalid.
  /// @throws std::runtime_error If the connection fails.
  Task<void> ConnectRenderChannel(std::string address) override {
    if (address.empty()) throw std::invalid_argument("Render channel address is missing");
    auto streams = co_await ConnectLocalRender(std::move(address));
    server_.emplace(RenderServer::Attach(UseApplication(), entry_resolver_, std::move(streams)));
  }

private:
  RenderServer::EntryResolver entry_resolver_;
  std::optional<RenderServer> server_;
};

/// @brief Establishes an independent byte transport through one PluginKit managed call.
/// @param extension Live handle created for RenderExtensions. Retain the handle for the life of the connection.
/// @return A task yielding an owning RenderClient. Frame delivery is independent of subsequent managed calls.
/// @tparam Handle PluginKit extension handle exposing RenderExtension through operator->().
template<class Handle>
Task<RenderClient> ConnectPluginRender(Handle& extension) {
  auto listener = LocalRenderListener::Create();
  co_await extension->ConnectRenderChannel(listener.Address());
  auto streams = co_await listener.Accept();
  co_return RenderClient::Connect(std::move(streams));
}

#endif

} // namespace huxerui::remote_render
