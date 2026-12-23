#pragma once

#include "marstek_ct003/protocol.h"
#include "p1_reader.h"

#include <cmath>
#include <limits>

// Converts the merged P1 snapshot used by the web/MQTT paths into the grid
// values expected by CT003 batteries. Keeping this independent of the latest
// telegram type matters for meters that split fields across telegram types.
inline MarstekCT003::Grid makeCT003Grid(const P1Data& data) {
  MarstekCT003::Grid grid;
  const auto toWatts = [](float imported, float exported, int32_t& watts) {
    const double net = std::round((double(imported) - double(exported)) * 1000.0);
    if (!std::isfinite(net) || net < std::numeric_limits<int32_t>::min() ||
        net > std::numeric_limits<int32_t>::max()) return false;
    watts = static_cast<int32_t>(net);
    return true;
  };

  if (!data.valid || !toWatts(data.powerConsumed, data.powerProduced, grid.totalW)) {
    return grid;
  }
  grid.valid = true;

  const float imported[] = {data.powerImportL1, data.powerImportL2, data.powerImportL3};
  const float exported[] = {data.powerExportL1, data.powerExportL2, data.powerExportL3};
  const float voltage[] = {data.voltageL1, data.voltageL2, data.voltageL3};
  const float current[] = {data.currentL1, data.currentL2, data.currentL3};

  for (size_t i = 0; i < 3; ++i) {
    // The current P1Data uses zero for an unreported value. Do not mark all
    // three phases present just because the fields happen to be zero: use
    // non-zero power, voltage or current as evidence that the phase is known.
    const bool present = imported[i] != 0.0f || exported[i] != 0.0f ||
                         voltage[i] > 0.0f || current[i] > 0.0f;
    if (present && toWatts(imported[i], exported[i], grid.phaseW[i])) {
      grid.phaseMask |= 1u << i;
    }
  }

  // A single-phase meter often reports total power but no per-phase values.
  // Voltage/current on L2/L3 or any per-phase power on those phases rules out
  // this fallback, so a three-phase meter is not accidentally collapsed to A.
  const bool noOtherPhases = imported[1] == 0.0f && imported[2] == 0.0f &&
                             exported[1] == 0.0f && exported[2] == 0.0f &&
                             voltage[1] <= 0.0f && voltage[2] <= 0.0f &&
                             current[1] <= 0.0f && current[2] <= 0.0f;
  if (grid.phaseW[0] == 0 && data.voltageL1 > 0.0f && noOtherPhases) {
    grid.phaseW[0] = grid.totalW;
    grid.phaseMask |= 1u;
  }

  const auto energyUnits = [](double kWh) -> uint32_t {
    const double units = std::round(kWh * 10000.0);  // 0.1 Wh units
    if (!std::isfinite(units) || units < 0 || units > std::numeric_limits<uint32_t>::max()) {
      return 0;
    }
    return static_cast<uint32_t>(units);
  };

  // The current parser maps total-only meters (1.8.0/2.8.0) to T1, so both
  // total-only and split-tariff meters produce useful CT003 energy registers.
  grid.energy[0] = energyUnits(data.consumptionT1);
  grid.energy[1] = energyUnits(data.consumptionT2);
  grid.energy[2] = energyUnits(data.productionT1);
  grid.energy[3] = energyUnits(data.productionT2);
  return grid;
}
