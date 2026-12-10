#pragma once

#include <huxerui/remote_render.h>

#include <span>
#include <variant>

namespace huxerui::remote_render::detail {

using DrawingOperation = std::variant<DrawRectCommand, DrawCircleCommand, DrawLineCommand, DrawArcCommand,
                                      DrawBorderCommand, DrawImageCommand, PushClipCommand, PopClipCommand,
                                      PushTransformCommand, PopTransformCommand>;
using DrawingProgram = std::vector<DrawingOperation>;

/// Encodes the portable drawing subset while the producer's scene is borrowed.
/// @param frame Committed frame supplied by OffscreenSession::WithFrame().
/// @return Owned commands, or an empty optional when the complete frame needs pixel fallback.
std::optional<Bytes> EncodeDrawingCommands(const RenderFrame& frame);

/// Validates and owns the complete drawing program before exposing it to a Canvas painter.
/// @param bytes Complete encoded command stream, including its terminator.
/// @return Ordered paint operations and immutable resources used during replay.
/// @throws ProtocolError If the stream exceeds its limits or contains invalid operations.
DrawingProgram DecodeDrawingCommands(std::span<const std::byte> bytes);

/// Appends the portable commands to the caller's active paint context.
/// @param commands Validated program returned by DecodeDrawingCommands().
/// @param paint Active context that supplies the destination transform and clip.
void ReplayDrawingCommands(const DrawingProgram& commands, PaintContext& paint);

} // namespace huxerui::remote_render::detail
