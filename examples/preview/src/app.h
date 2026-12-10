#pragma once

#include <huxerui/app.h>

extern const huxerui::Application application;

/// @brief Resolves the demo entries compiled into this application.
/// @param entry_id Component identifier requested by the preview runner.
/// @return The matching component factory, or an empty function for unknown entries.
huxerui::ViewFactory ResolvePreviewEntry(std::string_view entry_id);
