#include "../../src/app.h"

#include <huxerui/remote_render_local.h>

#include <windows.h>
#include <shellapi.h>

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

/// @return The Windows command-line arguments encoded as UTF-8, or an empty list on failure.
std::vector<std::string> PreviewArguments() {
  int count = 0;
  const std::unique_ptr<wchar_t*, decltype(&LocalFree)> arguments(
      CommandLineToArgvW(GetCommandLineW(), &count), LocalFree);
  if (!arguments) return {};

  std::vector<std::string> utf8;
  utf8.reserve(count);
  for (int index = 0; index < count; ++index) {
    const auto* argument = arguments.get()[index];
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argument, -1, nullptr, 0, nullptr, nullptr);
    if (size == 0) return {};
    std::string value(size, '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argument, -1, value.data(), size, nullptr, nullptr) == 0) {
      return {};
    }
    value.pop_back();
    utf8.push_back(std::move(value));
  }
  return utf8;
}

} // namespace

int main(int argc, char** argv) {
  if (argc > 1 && std::string_view(argv[1]).starts_with("--render-")) {
    auto arguments = PreviewArguments();
    if (arguments.empty()) return 1;
    std::vector<char*> pointers;
    pointers.reserve(arguments.size());
    for (auto& argument : arguments) pointers.push_back(argument.data());
    if (auto result = huxerui::remote_render::RunRenderPreview(static_cast<int>(pointers.size()), pointers.data(),
                                                             application, ResolvePreviewEntry)) {
      return *result;
    }
  }
  return huxerui::RunApplication();
}
