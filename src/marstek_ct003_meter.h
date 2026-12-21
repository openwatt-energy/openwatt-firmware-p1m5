#pragma once

#include "marstek_ct003/protocol.h"
#include "p1_reader.h"

#include <cmath>
#include <limits>

inline MarstekCT003::Grid makeCT003Grid(const P1Data& data, const P1Data& counters) {
  MarstekCT003::Grid grid;
  const auto toWatts = [](float imported, float exported, int32_t& watts) {
    const double net = std::round((double(imported) - double(exported)) * 1000.0);
    if (!std::isfinite(net) || net < std::numeric_limits<int32_t>::min() ||
        net > std::numeric_limits<int32_t>::max()) return false;
    watts = static_cast<int32_t>(net);
    return true;
  };

  if (!data.valid || data.powerConsumed < 0 || data.powerProduced < 0 ||
      !toWatts(data.powerConsumed, data.powerProduced, grid.totalW)) return grid;

  grid.valid = true;
  const float imported[] = {data.powerImportL1, data.powerImportL2, data.powerImportL3};
  const float exported[] = {data.powerExportL1, data.powerExportL2, data.powerExportL3};
  for (size_t i = 0; i < 3; ++i) {
    if (imported[i] >= 0 && exported[i] >= 0 &&
        toWatts(imported[i], exported[i], grid.phaseW[i])) grid.phaseMask |= 1u << i;
  }

  // The HW3 parser uses a negative sentinel for missing measurements.
  if (!(grid.phaseMask & 1) && data.voltageL1 > 0 && data.voltageL2 <= 0 && data.voltageL3 <= 0 &&
      data.currentL2 <= 0 && data.currentL3 <= 0 &&
      imported[1] < 0 && imported[2] < 0 && exported[1] < 0 && exported[2] < 0) {
    grid.phaseW[0] = grid.totalW;
    grid.phaseMask |= 1;
  }

  const auto energyUnits = [](double kWh) -> uint32_t {
    const double units = std::round(kWh * 10000.0);
    if (!std::isfinite(units) || units < 0 || units > std::numeric_limits<uint32_t>::max()) return 0;
    return static_cast<uint32_t>(units);
  };

  const bool splitImport = counters.energyTariffMask & 0x1f;
  const bool splitExport = counters.energyTariffMask & 0x3e0;
  grid.energy[0] = energyUnits(counters.hasConsumptionTotal && !splitImport ?
                               counters.consumptionTotalKWh : counters.consumptionT1);
  grid.energy[1] = energyUnits(counters.consumptionT2);
  grid.energy[2] = energyUnits(counters.hasProductionTotal && !splitExport ?
                               counters.productionTotalKWh : counters.productionT1);
  grid.energy[3] = energyUnits(counters.productionT2);
  return grid;
}
