#pragma once
#include "mapper.h"
#include "mapper_000.h"
#include "mapper_001.h"
#include "mapper_002.h"
#include "mapper_003.h"
#include "mapper_004.h"

static const uint8_t SUPPORTED_MAPPERS[] = {0, 1, 2, 3, 4};

static inline bool mapper_is_supported(uint8_t id) {
  for (size_t i = 0; i < sizeof(SUPPORTED_MAPPERS) / sizeof(SUPPORTED_MAPPERS[0]); i++)
    if (SUPPORTED_MAPPERS[i] == id) return true;
  return false;
}