#pragma once

#include <cstdint>

namespace star {
struct XTRAMetadataShared {
  uint32_t valid_flag;
  uint32_t value_len;
  char data[];
};
static_assert(sizeof(XTRAMetadataShared) == 8);
}
