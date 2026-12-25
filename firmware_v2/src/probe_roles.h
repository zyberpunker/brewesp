#pragma once

#include <Arduino.h>

struct FoundProbe {
  String rom;  // empty: the address read failed
  float raw_c = NAN;
};

struct ProbeRoleSelection {
  int beer = -1;
  int chamber = -1;
};

inline ProbeRoleSelection selectProbeRoles(const FoundProbe *found, size_t count, const String &beer_rom,
                                           const String &chamber_rom) {
  ProbeRoleSelection roles;
  // Saved ROMs first, so a role without one can never take the other role's probe.
  for (size_t index = 0; index < count; ++index) {
    const int slot = static_cast<int>(index);
    if (roles.beer < 0 && !beer_rom.isEmpty() && found[index].rom.equalsIgnoreCase(beer_rom)) {
      roles.beer = slot;
    } else if (roles.chamber < 0 && !chamber_rom.isEmpty() && !chamber_rom.equalsIgnoreCase(beer_rom) &&
               found[index].rom.equalsIgnoreCase(chamber_rom)) {
      roles.chamber = slot;
    }
  }
  // One search pass can report a device twice, so another slot may still be the other role's probe.
  const auto taken = [found](int slot, int other) {
    return slot == other || (other >= 0 && !found[slot].rom.isEmpty() && found[slot].rom == found[other].rom);
  };
  for (size_t index = 0; index < count; ++index) {
    const int slot = static_cast<int>(index);
    if (roles.beer < 0 && beer_rom.isEmpty() && !taken(slot, roles.chamber)) {
      roles.beer = slot;
    } else if (roles.chamber < 0 && chamber_rom.isEmpty() && !taken(slot, roles.beer)) {
      roles.chamber = slot;
    }
  }
  return roles;
}
