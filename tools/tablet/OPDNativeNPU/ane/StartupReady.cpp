// SPDX-License-Identifier: BSD-2-Clause-Patent
// Leave headroom below npud's 90 C pause threshold during model compilation.
#include <sys/sysctl.h>
#include "Opd2515TelemetryProto.h"

int main() {
    Opd2515CoreTelemetryV1 t{};
    size_t n = sizeof(t);
    if (sysctlbyname("kern.opd2515.telemetry", &t, &n, nullptr, 0) ||
        n != sizeof(t) || t.structSize != n || t.abiVersion != OPD_TELEMETRY_ABI_VERSION ||
        !(t.flags & OPD_TELEM_FLAG_TSENS) || !t.tsensValidCount ||
        !opd_tsens_is_valid(t.tsensMaxDeciC)) return 2;
    return (t.thermalPressure == 0 && t.tsensMaxDeciC > 0 && t.tsensMaxDeciC < 790) ? 0 : 1;
}
