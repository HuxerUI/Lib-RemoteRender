#include "drawing_commands.h"
#include "protocol.h"

#include <algorithm>

namespace huxerui::remote_render::detail {

template<class S>
void Fields(S& stream, StrokeStyle& style) {
  stream(style.width, style.cap, style.join, style.miter_limit, style.dash_pattern, style.dash_offset);
}

namespace {

constexpr unsigned maximum_operations = 65535;
constexpr std::size_t maximum_stack_depth = 512;
constexpr std::size_t maximum_dash_count = 8192;

enum class Operation : std::uint8_t {
  End, Rectangle, Circle, PushClip, PopClip, PushTransform, PopTransform, Line, Arc, Border, Image,
};

enum class ImageStorage : std::uint8_t { Encoded, Rgba8 };

bool ValidBounds(Rect rect) noexcept {
  return rect.width >= 0 && rect.height >= 0;
}

bool ValidStroke(const StrokeStyle& style) {
  return style.width >= 0 && style.cap <= StrokeCap::Square && style.join <= StrokeJoin::Bevel &&
      style.miter_limit >= 1 && std::ranges::all_of(style.dash_pattern, [](float length) { return length >= 0; });
}

std::uint64_t ImageBytes(std::uint32_t width, std::uint32_t height) noexcept {
  return static_cast<std::uint64_t>(width) * height * 4;
}

bool ValidImageExtent(std::uint32_t width, std::uint32_t height, std::size_t remaining) noexcept {
  return width > 0 && height > 0 && width <= max_pixel_extent && height <= max_pixel_extent &&
      ImageBytes(width, height) <= remaining;
}

class Recording {
public:
  bool Node(const RenderNode& node, unsigned depth = 0) {
    if (!node.visible) return true;
    if (depth >= 120 || node.opacity != 1.0F) return false;

    PushTransform({.translate_x = node.offset.x, .translate_y = node.offset.y});
    PushTransform(node.transform);
    if (!Paint(node.content)) return false;

    if (!node.children.empty()) {
      for (const auto& clip : node.child_clips) {
        auto rect = std::get_if<PushClipCommand>(&clip);
        if (!rect || !rect->corner_radii.IsUniform()) return false;
        Write(Operation::PushClip, rect->rect, rect->corner_radii.top_left);
        if (!WithinBudget()) return false;
      }
      PushTransform(node.children_transform);
      for (const auto* child : node.children) {
        if (child && !Node(*child, depth + 1)) return false;
      }
      Write(Operation::PopTransform);
      for (std::size_t index = 0; index < node.child_clips.size(); ++index) Write(Operation::PopClip);
    }
    if (!Paint(node.foreground)) return false;
    Write(Operation::PopTransform);
    Write(Operation::PopTransform);
    return WithinBudget();
  }

  std::optional<Bytes> Finish() {
    Write(Operation::End);
    if (encoder_.Size() > max_frame_size) return std::nullopt;
    return encoder_.Take();
  }

private:
  template<class... T>
  void Write(Operation operation, T... values) {
    encoder_(operation, values...);
    ++operation_count_;
    if (operation == Operation::PushClip || operation == Operation::PushTransform) ++stack_depth_;
    if (operation == Operation::PopClip || operation == Operation::PopTransform) --stack_depth_;
  }

  void PushTransform(Transform2D transform) {
    Write(Operation::PushTransform, transform);
  }

  bool WithinBudget() const noexcept {
    return operation_count_ <= maximum_operations && stack_depth_ <= maximum_stack_depth &&
        encoder_.Size() < max_frame_size;
  }

  bool WriteImage(const DrawImageCommand& command) {
    return std::visit([&](const auto& image) {
      const auto width = image.PixelWidth();
      const auto height = image.PixelHeight();
      if (!ValidImageExtent(width, height, remaining_image_bytes_)) return false;
      constexpr bool encoded = std::is_same_v<std::decay_t<decltype(image)>, ImageAsset>;
      const auto pixels = [&] {
        if constexpr (encoded) return image.EncodedBytes();
        else return image.Pixels();
      }();
      Write(Operation::Image, command.source, command.destination, command.sampling, command.opacity,
            encoded ? ImageStorage::Encoded : ImageStorage::Rgba8, width, height, image.Scale(),
            static_cast<std::uint32_t>(pixels.size()));
      if (!WithinBudget() || pixels.size() > max_frame_size - encoder_.Size()) return false;
      encoder_.WriteBytes(pixels);
      remaining_image_bytes_ -= ImageBytes(width, height);
      return true;
    }, command.image);
  }

  bool Paint(const Drawing& drawing) {
    if (!WithinBudget()) return false;
    for (const auto& command : drawing.Commands()) {
      if (auto rectangle = std::get_if<DrawRectCommand>(&command)) {
        auto color = std::get_if<Color>(&rectangle->brush.Get());
        if (!color || !rectangle->corner_radii.IsUniform()) return false;
        Write(Operation::Rectangle, rectangle->rect, *color, rectangle->corner_radii.top_left);
      } else if (auto circle = std::get_if<DrawCircleCommand>(&command)) {
        Write(Operation::Circle, circle->center, circle->radius, circle->color);
      } else if (auto line = std::get_if<DrawLineCommand>(&command)) {
        if (line->style.dash_pattern.size() > maximum_dash_count) return false;
        Write(Operation::Line, line->start, line->end, line->color, line->style);
      } else if (auto arc = std::get_if<DrawArcCommand>(&command)) {
        if (arc->style.dash_pattern.size() > maximum_dash_count) return false;
        Write(Operation::Arc, arc->center, arc->radius, arc->start_angle, arc->sweep_angle, arc->color, arc->style);
      } else if (auto border = std::get_if<DrawBorderCommand>(&command)) {
        if (!border->corner_radii.IsUniform() || border->style.dash_pattern.size() > maximum_dash_count) return false;
        Write(Operation::Border, border->rect, border->color, border->style, border->corner_radii.top_left);
      } else if (auto image = std::get_if<DrawImageCommand>(&command)) {
        if (!WriteImage(*image)) return false;
      } else if (auto clip = std::get_if<PushClipCommand>(&command)) {
        if (!clip->corner_radii.IsUniform()) return false;
        Write(Operation::PushClip, clip->rect, clip->corner_radii.top_left);
      } else if (std::holds_alternative<PopClipCommand>(command)) {
        Write(Operation::PopClip);
      } else if (auto transform = std::get_if<PushTransformCommand>(&command)) {
        PushTransform(transform->transform);
      } else if (std::holds_alternative<PopTransformCommand>(command)) {
        Write(Operation::PopTransform);
      } else {
        return false;
      }
      if (!WithinBudget()) return false;
    }
    return true;
  }

  Encoder encoder_;
  std::size_t remaining_image_bytes_ = max_frame_size;
  std::size_t stack_depth_ = 0;
  std::uint32_t operation_count_ = 0;
};

DrawImageCommand ReadImage(Decoder& decoder, std::size_t& remaining_image_bytes) {
  DrawImageCommand command;
  ImageStorage storage;
  std::uint32_t width, height, size;
  float scale;
  decoder(command.source, command.destination, command.sampling, command.opacity, storage, width, height, scale, size);
  if (!ValidBounds(command.source) || !ValidBounds(command.destination) || command.sampling > ImageSampling::Linear ||
      command.opacity < 0 || command.opacity > 1 || storage > ImageStorage::Rgba8 ||
      !ValidImageExtent(width, height, remaining_image_bytes) || scale <= 0 || !size) {
    throw ProtocolError("Invalid drawing image");
  }
  const auto pixels = decoder.ReadBytes(size);
  if (storage == ImageStorage::Rgba8 && pixels.size() != ImageBytes(width, height)) {
    throw ProtocolError("Invalid drawing bitmap size");
  }
  try {
    if (storage == ImageStorage::Encoded) {
      auto asset = ImageAsset::CopyEncoded(pixels, scale);
      if (asset.PixelWidth() != width || asset.PixelHeight() != height) {
        throw ProtocolError("Drawing image metadata does not match its payload");
      }
      command.image = std::move(asset);
    } else {
      command.image = Bitmap::FromRgba8(width, height, Bytes(pixels.begin(), pixels.end()), scale);
    }
  } catch (const std::invalid_argument&) {
    throw ProtocolError("Invalid drawing image payload");
  }
  remaining_image_bytes -= ImageBytes(width, height);
  return command;
}

} // namespace

std::optional<Bytes> EncodeDrawingCommands(const RenderFrame& frame) {
  Recording recording;
  if (frame.scene.root && !recording.Node(*frame.scene.root)) return std::nullopt;
  return recording.Finish();
}

DrawingProgram DecodeDrawingCommands(std::span<const std::byte> bytes) {
  if (bytes.size() > max_frame_size) throw ProtocolError("Drawing program exceeds its byte limit");
  Decoder decoder(bytes);
  std::vector<Operation> stack;
  DrawingProgram commands;
  std::size_t remaining_image_bytes = max_frame_size;
  for (;;) {
    Operation operation;
    decoder(operation);
    switch (operation) {
      case Operation::End:
        if (!stack.empty()) throw ProtocolError("Unbalanced drawing commands");
        decoder.Finish();
        return commands;
      case Operation::Rectangle: {
        Rect bounds;
        Color color;
        float radius;
        decoder(bounds, color, radius);
        if (!ValidBounds(bounds) || radius < 0) throw ProtocolError("Invalid rectangle");
        commands.emplace_back(DrawRectCommand{bounds, color, radius});
        break;
      }
      case Operation::Circle: {
        Point center;
        float radius;
        Color color;
        decoder(center, radius, color);
        if (radius < 0) throw ProtocolError("Invalid circle");
        commands.emplace_back(DrawCircleCommand{center, radius, color});
        break;
      }
      case Operation::Line: {
        DrawLineCommand line;
        decoder(line.start, line.end, line.color, line.style);
        if (!ValidStroke(line.style)) throw ProtocolError("Invalid line stroke");
        commands.emplace_back(std::move(line));
        break;
      }
      case Operation::Arc: {
        DrawArcCommand arc;
        decoder(arc.center, arc.radius, arc.start_angle, arc.sweep_angle, arc.color, arc.style);
        if (arc.radius < 0 || !ValidStroke(arc.style)) throw ProtocolError("Invalid arc");
        commands.emplace_back(std::move(arc));
        break;
      }
      case Operation::Border: {
        DrawBorderCommand border;
        float radius;
        decoder(border.rect, border.color, border.style, radius);
        if (!ValidBounds(border.rect) || radius < 0 || !ValidStroke(border.style)) {
          throw ProtocolError("Invalid border");
        }
        border.corner_radii = CornerRadii{radius};
        commands.emplace_back(std::move(border));
        break;
      }
      case Operation::Image:
        commands.emplace_back(ReadImage(decoder, remaining_image_bytes));
        break;
      case Operation::PushClip: {
        Rect bounds;
        float radius;
        decoder(bounds, radius);
        if (!ValidBounds(bounds) || radius < 0) throw ProtocolError("Invalid clip");
        commands.emplace_back(PushClipCommand{bounds, radius});
        stack.push_back(Operation::PopClip);
        break;
      }
      case Operation::PushTransform: {
        Transform2D transform;
        decoder(transform);
        commands.emplace_back(PushTransformCommand{transform});
        stack.push_back(Operation::PopTransform);
        break;
      }
      case Operation::PopClip:
      case Operation::PopTransform:
        if (stack.empty() || stack.back() != operation) throw ProtocolError("Invalid drawing command stack");
        stack.pop_back();
        if (operation == Operation::PopClip) commands.emplace_back(PopClipCommand{});
        else commands.emplace_back(PopTransformCommand{});
        break;
      default:
        throw ProtocolError("Unknown drawing command");
    }
    if (stack.size() > maximum_stack_depth || commands.size() > maximum_operations) {
      throw ProtocolError("Drawing program exceeds its limit");
    }
  }
}

void ReplayDrawingCommands(const DrawingProgram& commands, PaintContext& paint) {
  for (const auto& command : commands) {
    std::visit([&paint](const auto& operation) {
      using T = std::decay_t<decltype(operation)>;
      if constexpr (std::is_same_v<T, DrawRectCommand>) {
        paint.DrawRect(operation.rect, operation.brush, operation.corner_radii);
      } else if constexpr (std::is_same_v<T, DrawCircleCommand>) {
        paint.DrawCircle(operation.center, operation.radius, operation.color);
      } else if constexpr (std::is_same_v<T, DrawLineCommand>) {
        paint.DrawLine(operation.start, operation.end, operation.color, operation.style);
      } else if constexpr (std::is_same_v<T, DrawArcCommand>) {
        paint.DrawArc(operation.center, operation.radius, operation.start_angle, operation.sweep_angle, operation.color,
                      operation.style);
      } else if constexpr (std::is_same_v<T, DrawBorderCommand>) {
        paint.DrawBorder(operation.rect, operation.color, operation.style, operation.corner_radii);
      } else if constexpr (std::is_same_v<T, DrawImageCommand>) {
        std::visit([&](const auto& image) {
          paint.DrawImageRect(image, operation.source, operation.destination, operation.sampling, operation.opacity);
        }, operation.image);
      } else if constexpr (std::is_same_v<T, PushClipCommand>) {
        paint.PushClip(operation.rect, operation.corner_radii);
      } else if constexpr (std::is_same_v<T, PopClipCommand>) {
        paint.PopClip();
      } else if constexpr (std::is_same_v<T, PushTransformCommand>) {
        paint.PushTransform(operation.transform);
      } else if constexpr (std::is_same_v<T, PopTransformCommand>) {
        paint.PopTransform();
      }
    }, command);
  }
}

} // namespace huxerui::remote_render::detail
