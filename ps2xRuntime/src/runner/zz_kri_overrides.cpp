#include "game_overrides.h"

// The Mark of Kri (USA), SCUS_971.40.
namespace
{
    void applyMarkOfKriOverrides(PS2Runtime &runtime)
    {
        // sceMtapGetConnection: the runtime pad layer has one slot per port, so report
        // no multitap. Otherwise sysControlSystem opens slots 1-3 and fails to init.
        ps2_game_overrides::bindAddressHandler(runtime, 0x0036B8E0u, "ret0");
    }
}

PS2_REGISTER_GAME_OVERRIDE("Mark of Kri: no multitap", "SCUS_971.40", 0x00100008u, 0u, applyMarkOfKriOverrides);
