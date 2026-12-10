#ifndef HUXERUI_REMOTE_RENDER_EXTENSION_H
#define HUXERUI_REMOTE_RENDER_EXTENSION_H

/// @file
/// @brief Publish this contract in the host's PluginKit SDK to accept remote rendering extensions.

#include <huxerui/pluginkit/contract.h>
#include <huxerui/task.h>

#include <string>

namespace huxerui::remote_render {

/// @brief Bootstraps a render connection through the selected PluginKit extension.
class HPK_REMOTE_CONTRACT("org.huxerui.remoterender.channel", 1) RenderExtension {
public:
  virtual ~RenderExtension() = default;

  /// Connects the active extension to the host's private local endpoint.
  /// @param address Address of a single-use listener owned by the host.
  /// @return A task completing after the worker has attached its render server.
  virtual Task<void> ConnectRenderChannel(std::string address) = 0;
};

/// @brief Extension point published to packages that provide remotely rendered components.
inline constexpr pluginkit::ExtensionPoint<RenderExtension> RenderExtensions{
    "org.huxerui.remoterender.components",
};

} // namespace huxerui::remote_render

#endif
