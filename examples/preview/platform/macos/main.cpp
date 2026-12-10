#include "../../src/app.h"

#include <huxerui/remote_render_local.h>

int main(int argc, char** argv) {
  if (auto result = huxerui::remote_render::RunRenderPreview(argc, argv, application, ResolvePreviewEntry)) {
    return *result;
  }
  return huxerui::RunApplication();
}
