#pragma once

#include <huxerui/text_input.h>

namespace huxerui::remote_render::detail {

/// Mirrors a bounded editor value for the host's synchronous platform text-input callbacks.
class TextMirror final {
public:
  /// Initializes the mirror from authoritative UTF-8 text and absolute selection.
  /// @param value Producer value without a prior composition.
  /// @return True when the text and selection can seed the mirror.
  bool Reset(TextEditingValue value);

  /// Stages a complete platform batch and publishes it only after all edits can be mirrored.
  /// @param commands Ordered edits expressed in the platform's text or composition coordinates.
  /// @return True when every edit was applied to the local value.
  bool Apply(const std::vector<TextInputCommand>& commands);

  /// @return The current speculative value until the next producer acknowledgment.
  const TextEditingValue& Value() const noexcept;

  /// Resolves surrounding text without dividing a Unicode scalar at either UTF-16 boundary.
  /// @param session Host text-input session identifier.
  /// @param start Requested absolute UTF-16 start.
  /// @param length Requested length in UTF-16 code units.
  /// @return Owned context and current selection or a rejection for an invalid range.
  TextInputContext Context(TextInputSessionId session, TextOffset start, TextOffset length) const;

private:
  struct Composition {
    TextRange range;
    TextSelection selection;
    std::string original;
  };

  bool ApplyCommand(const TextInputCommand& command);

  TextOffset Replace(TextRange range, std::string_view replacement);

  void BeginComposition(TextRange range);

  bool DeleteSurrounding(const TextInputCommand& command);

  bool Delete(TextRange range);

  TextEditingValue value_;
  std::optional<Composition> baseline_;
};

} // namespace huxerui::remote_render::detail
