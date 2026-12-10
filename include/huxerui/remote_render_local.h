#pragma once

/// @file
/// @brief Same-machine render transport and the windowless desktop preview entry point.

#include <huxerui/remote_render.h>

namespace huxerui::remote_render {

/// @brief A single-peer local listener backed by a Unix socket or a Windows named pipe.
///
/// Give Address() to the selected peer through its existing launch or activation channel.
/// On Windows both processes must run in the same logon session.
class LocalRenderListener final {
public:
  /// Creates a private local endpoint for one peer.
  /// @return An owning listener that releases an unused endpoint on retirement.
  /// @throws std::runtime_error If the platform transport is unavailable or the endpoint cannot be created.
  static LocalRenderListener Create();

  LocalRenderListener(const LocalRenderListener&) = delete;

  LocalRenderListener& operator=(const LocalRenderListener&) = delete;

  LocalRenderListener(LocalRenderListener&&) noexcept;

  LocalRenderListener& operator=(LocalRenderListener&&) noexcept;

  ~LocalRenderListener();

  /// @return The Unix socket path or Windows named pipe address. Pass it unchanged to ConnectLocalRender().
  /// @throws std::logic_error If the listener has been moved from.
  std::string Address() const;

  /// Waits for the single peer off the application thread and transfers the connection to the returned streams.
  /// @return A lazy task yielding the streams and available shared-frame capability. Await once on the application thread.
  /// @throws std::logic_error On awaiting a second accept or accepting on a moved-from listener.
  /// @throws std::runtime_error If the platform cannot accept the connection.
  Task<RenderStreams> Accept();

private:
  class Impl;
  explicit LocalRenderListener(std::shared_ptr<Impl> impl);
  std::shared_ptr<Impl> impl_;
};

/// @brief Connects to the platform endpoint created by LocalRenderListener.
/// @param address Exact value returned by LocalRenderListener::Address(), supplied through launch or activation.
/// @return A lazy task yielding connected streams with their available shared-frame capability.
/// @throws std::invalid_argument If the address is invalid for the platform transport.
/// @throws std::runtime_error If the platform transport is unavailable or the connection fails.
Task<RenderStreams> ConnectLocalRender(std::string address);

/// @brief Connects to a Unix-domain render socket created by the receiving process.
/// @param path Private Unix socket path supplied through the peer's launch or activation channel.
/// @return A lazy task yielding the connected streams and available shared-frame capability.
/// @throws std::invalid_argument If the socket path is invalid.
/// @throws std::runtime_error If Unix-domain transport is unavailable or the connection fails.
Task<RenderStreams> ConnectLocalRenderSocket(std::string path);

/// @brief Adopts a connected POSIX stream socket.
/// @param descriptor Open connected socket descriptor. Ownership transfers even if setup fails.
/// @return Streams that share ownership of the socket. Unix-domain sockets may also supply shared-frame capability.
/// @throws std::runtime_error If POSIX sockets are unavailable or the descriptor cannot be configured.
RenderStreams AdoptRenderSocket(int descriptor);

/// @brief Handles a windowless render invocation before ordinary desktop application startup.
/// @param argc Argument count including the program name.
/// @param argv UTF-8 process arguments. Use --render-connect with a listener address for live rendering or
///     --render-output with a file path for a PNG snapshot. The invocation can also specify --render-entry,
///     --render-size (logical WIDTHxHEIGHT), --render-scale, and --render-resources (compiled package directory).
/// @param application Application declaration supplying its ordinary hooks and resources.
/// @param entry_resolver Entry resolver for components compiled into this executable.
/// @return Zero on successful render invocation, one on failure, or an empty value for ordinary application startup.
std::optional<int> RunRenderPreview(int argc, char* const* argv, const Application& application,
                                    RenderServer::EntryResolver entry_resolver);

} // namespace huxerui::remote_render
