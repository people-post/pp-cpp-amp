#pragma once

#include "common/CodedFailure.h"

namespace pp::adp {

/**
 * A layer's coded failure (its `Err` enum is the owning class's) is pp-cpp-common's `pp::CodedFailure`: one type for
 * every layer and library, so a wrapped error is the same type wherever it is read (docs/HOST_API.md). These names stay
 * for the code that spells them; they are aliases, not a second template.
 */
template <typename ErrEnum>
using CodedFailure = pp::CodedFailure<ErrEnum>;
template <typename T, typename ErrEnum>
using CodedRoe = pp::CodedRoe<T, ErrEnum>;

namespace detail {
using pp::detail::AppendFrom;
} // namespace detail

} // namespace pp::adp
