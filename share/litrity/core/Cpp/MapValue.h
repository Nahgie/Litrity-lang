#pragma once

#include "Cpp/AssociativeValue.h"

namespace litrity::cpp_runtime
{
// The existing source-level map is the flat unique-map family. This private
// spelling also serves the established typed format/Host construction helpers.
template <typename Key, typename Value> using Map = Associative<Key, Value, ContainerKind::FlatMap>;
}
