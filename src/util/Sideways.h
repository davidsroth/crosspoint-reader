#pragma once

#include <BoardConfig.h>

#include "CrossPointSettings.h"

// The Picco's Home, Library and Articles turn with the reader: sideways when books are read sideways.
inline bool piccoSideways() {
  return BoardConfig::isPicco() && (SETTINGS.orientation == CrossPointSettings::LANDSCAPE_CW ||
                                    SETTINGS.orientation == CrossPointSettings::LANDSCAPE_CCW);
}
