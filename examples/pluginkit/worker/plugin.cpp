#include "remote_render_extension.bindings.h"

#include <huxerui/huxerui.h>
#include <huxerui/pluginkit/plugin.h>

#include <huxerui/remote_render_pluginkit.h>

using namespace huxerui;
using namespace huxerui::pluginkit;
using namespace huxerui::remote_render;

namespace {

[[huxerui::composable]]
View WorkerPanel() {
  auto count = UseState(0);
  return Column{
      Button("Increment").With(Frame{.width = 120.0F, .height = 44.0F}).OnClick([count] { count += 1; }),
      Text("Rendered in the PluginKit worker").With(FontSize(20.0F)),
      Text(count),
  }.With(Padding(20.0F), Spacing(12.0F));
}

class Worker final : public WorkerRenderExtension {
public:
  explicit Worker(const PluginContext&) : WorkerRenderExtension([](std::string_view entry_id) -> ViewFactory {
    if (entry_id == "default") return WorkerPanel;
    return {};
  }) {}
};

void Activate(const PluginContext&) {}

void Deactivate(const PluginContext&) {}

} // namespace

HPK_EXPORT_PLUGIN(Activate, Deactivate, BindExtension<RenderExtension, Worker>(RenderExtensions))
