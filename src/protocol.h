#pragma once

#include <huxerui/remote_render.h>

#include <bit>
#include <cmath>
#include <limits>
#include <span>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

namespace huxerui::remote_render::detail {

constexpr std::uint32_t protocol_version = 2;
constexpr std::uint32_t max_message_size = 1024 * 1024;
constexpr std::uint32_t frame_chunk_size = 64 * 1024;
constexpr std::uint32_t max_frame_size = 32 * 1024 * 1024;
constexpr std::uint32_t max_pixel_extent = 4096;
constexpr std::size_t max_sessions = 4;

enum class Message : std::uint8_t {
  Hello = 1, Open, Close, Closed, Viewport, Visible, RequestFrame, Frame, FrameChunk, FrameAccepted,
  Input, InputResult, InputFocus, Text, TextEdit, TextResult, FrameRejected, Error,
};

/// Input event payload in wire tag order.
using InputEvent = std::variant<PointerEvent, ScrollInputEvent, KeyEvent>;

class ProtocolError final : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

template<class T> struct IsOptional : std::false_type {};
template<class T> struct IsOptional<std::optional<T>> : std::true_type {};
template<class T> struct IsVector : std::false_type {};
template<class T> struct IsVector<std::vector<T>> : std::true_type {};
template<class T> struct IsVariant : std::false_type {};
template<class... T> struct IsVariant<std::variant<T...>> : std::true_type {};

class Encoder {
public:
  template<class... T>
  void operator()(T&... value) {
    (Put(value), ...);
  }

  std::size_t Size() const noexcept {
    return bytes_.size();
  }

  void WriteBytes(std::span<const std::byte> bytes) {
    bytes_.insert(bytes_.end(), bytes.begin(), bytes.end());
  }

  Bytes Take() {
    return std::move(bytes_);
  }

private:
  template<class T>
  void Put(T& value) {
    if constexpr (std::is_same_v<T, bool>) {
      bytes_.push_back(static_cast<std::byte>(value));
    } else if constexpr (std::is_integral_v<T>) {
      auto bits = static_cast<std::make_unsigned_t<T>>(value);
      for (std::size_t index = 0; index < sizeof(T); ++index) {
        bytes_.push_back(static_cast<std::byte>(bits & 0xff));
        bits >>= 8;
      }
    } else if constexpr (std::is_enum_v<T>) {
      auto encoded = static_cast<std::uint32_t>(value);
      Put(encoded);
    } else if constexpr (std::is_floating_point_v<T>) {
      auto bits = std::bit_cast<std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>>(value);
      Put(bits);
    } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, Bytes>) {
      if (value.size() > max_frame_size) throw ProtocolError("Render byte string exceeds its limit");
      auto size = static_cast<std::uint32_t>(value.size());
      Put(size);
      auto data = std::as_bytes(std::span(value));
      bytes_.insert(bytes_.end(), data.begin(), data.end());
    } else if constexpr (IsVector<T>::value) {
      if (value.size() > 8192) throw ProtocolError("Render list exceeds its limit");
      auto size = static_cast<std::uint32_t>(value.size());
      Put(size);
      for (auto& item : value) Put(item);
    } else if constexpr (IsOptional<T>::value) {
      bool present = value.has_value();
      Put(present);
      if (present) Put(*value);
    } else if constexpr (IsVariant<T>::value) {
      auto index = static_cast<std::uint32_t>(value.index());
      Put(index);
      std::visit([this](auto& field) { this->Put(field); }, value);
    } else {
      Fields(*this, value);
    }
  }

  Bytes bytes_;
};

class Decoder {
public:
  explicit Decoder(std::span<const std::byte> bytes) : bytes_(bytes) {}

  template<class... T>
  void operator()(T&... value) {
    (Get(value), ...);
  }

  void Finish() const {
    if (!bytes_.empty()) throw ProtocolError("Unexpected render message data");
  }

  std::span<const std::byte> ReadBytes(std::size_t count) {
    if (count > bytes_.size()) throw ProtocolError("Truncated render message");
    auto result = bytes_.first(count);
    bytes_ = bytes_.subspan(count);
    return result;
  }

private:
  template<std::size_t Index = 0, class T>
  void GetVariant(T& value, std::uint32_t index) {
    if constexpr (Index < std::variant_size_v<T>) {
      if (index == Index) Get(value.template emplace<Index>());
      else GetVariant<Index + 1>(value, index);
    } else {
      throw ProtocolError("Invalid render variant");
    }
  }

  template<class T>
  void Get(T& value) {
    if constexpr (std::is_same_v<T, bool>) {
      auto byte = std::to_integer<unsigned>(ReadBytes(1).front());
      if (byte > 1) throw ProtocolError("Invalid render boolean");
      value = byte != 0;
    } else if constexpr (std::is_integral_v<T>) {
      auto bytes = ReadBytes(sizeof(T));
      std::make_unsigned_t<T> bits = 0;
      for (std::size_t index = 0; index < sizeof(T); ++index) {
        bits |= static_cast<decltype(bits)>(std::to_integer<unsigned>(bytes[index])) << (8 * index);
      }
      value = std::bit_cast<T>(bits);
    } else if constexpr (std::is_enum_v<T>) {
      std::uint32_t encoded;
      Get(encoded);
      if (encoded > static_cast<std::uint64_t>(std::numeric_limits<std::underlying_type_t<T>>::max())) {
        throw ProtocolError("Invalid render enumeration");
      }
      value = static_cast<T>(encoded);
    } else if constexpr (std::is_floating_point_v<T>) {
      std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t> bits;
      Get(bits);
      value = std::bit_cast<T>(bits);
      if (!std::isfinite(value)) throw ProtocolError("Nonfinite render geometry");
    } else if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, Bytes>) {
      std::uint32_t size;
      Get(size);
      auto bytes = ReadBytes(size);
      if constexpr (std::is_same_v<T, Bytes>) value.assign(bytes.begin(), bytes.end());
      else value.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    } else if constexpr (IsVector<T>::value) {
      std::uint32_t count;
      Get(count);
      if (count > 8192 || count > bytes_.size()) throw ProtocolError("Invalid render list size");
      value.resize(count);
      for (auto& item : value) Get(item);
    } else if constexpr (IsOptional<T>::value) {
      bool present;
      Get(present);
      if (present) Get(value.emplace());
      else value.reset();
    } else if constexpr (IsVariant<T>::value) {
      std::uint32_t index;
      Get(index);
      GetVariant(value, index);
    } else {
      Fields(*this, value);
    }
  }

  std::span<const std::byte> bytes_;
};

template<class... T>
Bytes Encode(T... fields) {
  Encoder encoder;
  encoder(fields...);
  return encoder.Take();
}

template<class S> void Fields(S&, std::monostate&) {}

template<class S, class A, class B>
void Fields(S& stream, std::pair<A, B>& value) {
  stream(value.first, value.second);
}

template<class S> void Fields(S& stream, Point& value) {
  stream(value.x, value.y);
}

template<class S> void Fields(S& stream, Size& value) {
  stream(value.width, value.height);
}

template<class S> void Fields(S& stream, Rect& value) {
  stream(value.x, value.y, value.width, value.height);
}

template<class S> void Fields(S& stream, Color& value) {
  stream(value.red, value.green, value.blue, value.alpha);
}

template<class S> void Fields(S& stream, Transform2D& value) {
  stream(value.m11, value.m12, value.m21, value.m22, value.translate_x, value.translate_y);
}

template<class S> void Fields(S& stream, KeyModifiers& value) {
  stream(value.shift, value.control, value.alt, value.meta);
}

template<class S> void Fields(S& stream, PointerEvent& value) {
  stream(value.type, value.pointer_id, value.position, value.device_kind, value.changed_button, value.pressed_buttons,
         value.modifiers);
}

template<class S> void Fields(S& stream, ScrollInputEvent& value) {
  stream(value.position, value.delta_x, value.delta_y, value.modifiers,
         value.kind, value.phase, value.release_velocity, value.platform_momentum);
}

template<class S> void Fields(S& stream, KeyEvent& value) {
  stream(value.type, value.key, value.text, value.modifiers, value.repeat);
}

template<class S> void Fields(S& stream, TextRange& value) {
  stream(value.start, value.end);
}

template<class S> void Fields(S& stream, TextSelection& value) {
  stream(value.anchor, value.active, value.affinity);
}

template<class S> void Fields(S& stream, TextInputCommand& value) {
  stream(value.kind, value.coordinate_space, value.target, value.selection_after, value.text,
         value.delete_before, value.delete_after, value.delete_unit);
}

template<class S> void Fields(S& stream, TextInputCommandBatch& value) {
  stream(value.session_id, value.commands);
}

template<class S> void Fields(S& stream, TextInputConfiguration& value) {
  stream(value.type, value.capitalization, value.action, value.multiline, value.secure, value.autocorrect,
         value.read_only, value.keyboard_policy);
}

template<class S> void Fields(S& stream, TextInputState& value) {
  stream(value.session_id, value.revision, value.content_revision, value.selection, value.composition);
}

template<class S> void Fields(S& stream, TextInputApplyResult& value) {
  stream(value.result_code, value.sync_action);
}

template<class S> void Fields(S& stream, TextInputContext& value) {
  stream(value.result_code, value.session_id, value.slice_start, value.total_length, value.text,
         value.selection, value.composition);
}

template<class S> void Fields(S& stream, TextInputGeometry& value) {
  stream(value.result_code, value.session_id, value.caret, value.range_rects);
}

template<class S> void Fields(S& stream, RemoteTextInput& value) {
  stream(value.viewport_revision, value.configuration, value.state, value.geometry, value.context,
         value.keyboard_visible);
}

template<class S> void Fields(S& stream, RemoteTextResult& value) {
  stream(value.sequence, value.session_id, value.result);
}

template<class S> void Fields(S& stream, RenderError& value) {
  stream(value.code, value.message);
}

template<class S> void Fields(S& stream, Viewport& value) {
  stream(value.size, value.pixel_scale);
}

template<class S> void Fields(S& stream, ResourceConfiguration& value) {
  std::string locale(value.locale.LanguageTag());
  stream(locale, value.display_scale);
  if constexpr (std::is_same_v<S, Decoder>) {
    value.locale = Locale::FromLanguageTag(locale);
  }
}

template<class S> void Fields(S& stream, RenderOptions& value) {
  stream(value.viewport, value.resource_configuration, value.preferred_format, value.live, value.text_input,
         value.damage_updates);
}

template<class S> void Fields(S& stream, RemoteFrameInfo& value) {
  stream(value.id, value.viewport_revision, value.viewport, value.pixel_scale,
         value.pixel_width, value.pixel_height, value.format, value.transfer);
}

template<class S> void Fields(S& stream, InputResult& value) {
  stream(value.sequence, value.dispatched, value.handled, value.consumed_scroll);
}

struct PixelPatch {
  std::uint64_t base = 0;
  std::uint32_t x = 0;
  std::uint32_t y = 0;
  std::uint32_t width = 0;
  std::uint32_t height = 0;
};

template<class S> void Fields(S& stream, PixelPatch& value) {
  stream(value.base, value.x, value.y, value.width, value.height);
}

inline bool ValidViewport(Size size, float scale) {
  const double width = std::ceil(static_cast<double>(size.width) * scale);
  const double height = std::ceil(static_cast<double>(size.height) * scale);
  return width >= 1 && height >= 1 && scale > 0 && width <= max_pixel_extent && height <= max_pixel_extent &&
      width * height * 4 <= max_frame_size;
}

inline bool ValidViewport(const Viewport& viewport) {
  return ValidViewport(viewport.size, viewport.pixel_scale);
}

} // namespace huxerui::remote_render::detail
