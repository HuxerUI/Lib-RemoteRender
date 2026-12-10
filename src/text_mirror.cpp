#include "text_mirror.h"

#include <algorithm>

namespace huxerui::remote_render::detail {
namespace {

bool IsBoundary(const AttributedText& text, TextOffset offset) {
  try {
    return text.TextInRange({offset, offset}).empty();
  } catch (const std::invalid_argument&) {
    return false;
  }
}

bool ValidValue(const TextEditingValue& value) {
  const AttributedText text(value.text);
  if (!IsBoundary(text, value.selection.anchor) || !IsBoundary(text, value.selection.active)) return false;
  return !value.composition || (value.composition->IsValid() &&
      IsBoundary(text, value.composition->start) && IsBoundary(text, value.composition->end));
}

TextOffset MoveByScalar(const AttributedText& text, TextOffset offset, TextOffset count, int direction) {
  while (count-- > 0 && (direction < 0 ? offset > 0 : offset < text.Length())) {
    offset += direction;
    if (!IsBoundary(text, offset)) offset += direction;
  }
  return offset;
}

TextOffset AfterDeletion(TextOffset offset, TextRange deletion) {
  return offset - std::clamp(offset - deletion.start, TextOffset{0}, deletion.end - deletion.start);
}

void ShiftAfterDeletion(TextSelection& selection, TextRange deletion) {
  selection.anchor = AfterDeletion(selection.anchor, deletion);
  selection.active = AfterDeletion(selection.active, deletion);
}

void ShiftAfterDeletion(TextRange& range, TextRange deletion) {
  range.start = AfterDeletion(range.start, deletion);
  range.end = AfterDeletion(range.end, deletion);
}

} // namespace

bool TextMirror::Reset(TextEditingValue value) {
  try {
    if (value.composition || !ValidValue(value)) return false;
    value_ = std::move(value);
    baseline_.reset();
    return true;
  } catch (const std::invalid_argument&) {
    return false;
  }
}

bool TextMirror::Apply(const std::vector<TextInputCommand>& commands) {
  if (commands.empty()) return false;
  try {
    auto staged = *this;
    for (const auto& command : commands) {
      if (!staged.ApplyCommand(command) || !ValidValue(staged.value_)) return false;
    }
    *this = std::move(staged);
    return true;
  } catch (const std::invalid_argument&) {
    return false;
  }
}

const TextEditingValue& TextMirror::Value() const noexcept {
  return value_;
}

TextInputContext TextMirror::Context(TextInputSessionId session, TextOffset start, TextOffset length) const {
  TextInputContext result;
  result.session_id = session;
  if (start < 0 || length < 0) return result;

  const AttributedText text(value_.text);
  start = std::min(start, text.Length());
  auto end = start + std::min(length, text.Length() - start);
  if (length) {
    if (!IsBoundary(text, start)) --start;
    if (!IsBoundary(text, end)) ++end;
    result.text = text.TextInRange({start, end});
  }
  result.result_code = TextInputResultCode::Ok;
  result.slice_start = start;
  result.total_length = text.Length();
  result.selection = value_.selection;
  result.composition = value_.composition;
  return result;
}

bool TextMirror::ApplyCommand(const TextInputCommand& command) {
  using Kind = TextInputCommandKind;
  auto& composition = value_.composition;
  const auto selection = value_.selection.Range();
  switch (command.kind) {
    case Kind::SetSelection:
      if (!command.selection_after) return false;
      value_.selection = *command.selection_after;
      return true;
    case Kind::BeginComposition:
      if (composition || !command.target || command.coordinate_space != TextInputCoordinateSpace::Text) return false;
      BeginComposition(*command.target);
      return true;
    case Kind::UpdateComposition: {
      if (!composition && command.target && command.coordinate_space != TextInputCoordinateSpace::Text) return false;
      auto target = composition.value_or(command.target.value_or(selection));
      if (composition && command.target) {
        if (command.coordinate_space != TextInputCoordinateSpace::Composition || !command.target->IsValid() ||
            command.target->end > composition->end - composition->start) return false;
        target = {composition->start + command.target->start, composition->start + command.target->end};
      }
      if (!composition) BeginComposition(target);
      const auto inserted = Replace(target, command.text);
      composition->end += inserted - (target.end - target.start);
      value_.selection = command.selection_after.value_or(TextSelection{composition->end, composition->end});
      return true;
    }
    case Kind::CommitText: {
      if (command.target && (composition || command.coordinate_space != TextInputCoordinateSpace::Text)) return false;
      const auto target = composition.value_or(command.target.value_or(selection));
      const auto end = target.start + Replace(target, command.text);
      composition.reset();
      baseline_.reset();
      value_.selection = command.selection_after.value_or(TextSelection{end, end});
      return true;
    }
    case Kind::FinishComposition:
      composition.reset();
      baseline_.reset();
      return true;
    case Kind::CancelComposition:
      if (composition && baseline_) {
        Replace(*composition, baseline_->original);
        value_.selection = baseline_->selection;
        composition.reset();
        baseline_.reset();
      }
      return !composition;
    case Kind::DeleteSurrounding:
      return DeleteSurrounding(command);
  }
  return false;
}

TextOffset TextMirror::Replace(TextRange range, std::string_view replacement) {
  const AttributedText text(value_.text);
  if (!range.IsValid()) throw std::invalid_argument("Invalid mirrored text range");
  const AttributedText inserted{std::string(replacement)};
  value_.text = text.TextInRange({0, range.start}) + inserted.PlainText() +
                text.TextInRange({range.end, text.Length()});
  return inserted.Length();
}

void TextMirror::BeginComposition(TextRange range) {
  baseline_ = Composition{range, value_.selection, AttributedText(value_.text).TextInRange(range)};
  value_.composition = range;
}

bool TextMirror::DeleteSurrounding(const TextInputCommand& command) {
  if (command.delete_before < 0 || command.delete_after < 0) return false;
  const auto selection = value_.selection.Range();
  const AttributedText text(value_.text);
  TextRange before{selection.start - std::min(selection.start, command.delete_before), selection.start};
  TextRange after{selection.end, selection.end + std::min(text.Length() - selection.end, command.delete_after)};
  if (command.delete_unit == TextInputUnit::UnicodeCodePoint) {
    before.start = MoveByScalar(text, before.end, command.delete_before, -1);
    after.end = MoveByScalar(text, after.start, command.delete_after, 1);
  } else if (command.delete_unit != TextInputUnit::Utf16CodeUnit) {
    return false;
  }
  return Delete(after) && Delete(before);
}

bool TextMirror::Delete(TextRange range) {
  if (range.IsCollapsed()) return true;
  const auto composition = value_.composition;
  if (composition && baseline_) {
    if (range.end <= composition->start) {
      ShiftAfterDeletion(baseline_->range, range);
      ShiftAfterDeletion(baseline_->selection, range);
    } else if (range.start >= composition->end) {
      const auto shift = baseline_->range.end - composition->end;
      ShiftAfterDeletion(baseline_->selection, {range.start + shift, range.end + shift});
    } else if (range.start < composition->start || range.end > composition->end) {
      return false;
    }
  }
  Replace(range, {});
  ShiftAfterDeletion(value_.selection, range);
  if (value_.composition) ShiftAfterDeletion(*value_.composition, range);
  return true;
}

} // namespace huxerui::remote_render::detail
