#pragma once

// SasConverter — "generate a CIAS element (leaf) from a SAS part".
//
// A PEAS semiconductor document is double-nested: {"semiconductor": {inputs, mosfet|diode|..,
// outputs}, "inputs": {...}}. sas_to_cias dispatches on the device discriminator:
//   mosfet -> a switch leaf (ports drain/gate/source). The atom carries onResistance +
//             gateThresholdVoltage; the CIAS emitter (P2) builds the `S` element + `.model SW`.
//   diode  -> a diode leaf (ports anode/cathode). The atom carries forwardVoltage; the emitter
//             builds the `D` element + `.model D`.
// Origins: REQUIREMENTS = ideal (idealized switch/diode defaults); DATASHEET = from
// datasheetInfo.electrical (modelParams.vto used for Vth only when allowStoredModelParams);
// MKF_MODEL throws. igbt is deferred (Phase 3).
//
// ABT #2705 leaves:
//   diode, multi-diode package (part.internalConnection; the electrical block describes ONE diode) ->
//             bridge (4 diodes; ports ac1/ac2/dcPlus/dcMinus), commonCathode (anode1/anode2/cathode),
//             commonAnode (anode/cathode1/cathode2), series (anode/common/cathode), independent dual
//             (anode1/cathode1/anode2/cathode2). One diode atom per diode, each from the per-diode block.
//   bjt    -> a transistor leaf (ports collector/base/emitter). Real: the atom carries the datasheet part
//             (subType = polarity) + electrical (dcCurrentGain required); the CIAS emitter builds the Q
//             card + .model NPN|PNP. Seed: inputs.designRequirements.polarity + minimumDcCurrentGain.
//   optocoupler (phototransistor/photodarlington output, one channel) -> LED diode atom (Vf at its test
//             current) + a controlled collector current I = min(CTR*i(LED), max(v(c,e),0)*Ic_sat/Vce_sat),
//             the LED current read through a 0 V sense in series with the LED (ports anode/cathode/
//             collector/emitter). CTR is a FRACTION, as optocoupler.json defines it.
// Missing or malformed data throws SasConversionError with a reason enum (never a default).

#include <nlohmann/json.hpp>
#include <string>
#include <cmath>
#include <algorithm>
#include <stdexcept>
#include <vector>
#include "Fidelity.hpp"

namespace SAS {

// ── DIDEAL (MKF) ideal-rectifier reference — THE single source of truth for the ideal diode's forward
// characteristic. sas_to_cias stamps the ideal diode leaf with forwardVoltage = IDEAL_DIODE_VF_REF, and the
// CIAS emitter back-solves the ngspice model as IS = I_ref·exp(-Vf_ref/Vt). So the emitted diode's drop is
// EXACTLY Vf(I) = IDEAL_DIODE_VF_REF + Vt·ln(I/I_ref). Any consumer that must COMPENSATE for this drop at
// design time (a converter sizing its turns ratio, etc.) must use ideal_diode_drop(I) below — so the
// design-time compensation and the emitted model can never drift apart. ──
constexpr double IDEAL_DIODE_VF_REF = 0.8334;    // forward drop at the reference current (-> IS=1e-14 @ 1 A)
constexpr double IDEAL_DIODE_I_REF  = 1.0;       // reference current the drop is rated at [A]
constexpr double IDEAL_DIODE_VT     = 0.025852;  // thermal voltage kT/q (ngspice 27 °C default == CIAS Vt)

// Forward drop of the DIDEAL rectifier at a given current — Vf(I) = Vf_ref + Vt·ln(I/I_ref).
inline double ideal_diode_drop(double current) {
    return IDEAL_DIODE_VF_REF + IDEAL_DIODE_VT * std::log(std::max(current, 1e-9) / IDEAL_DIODE_I_REF);
}

// Why a SAS lowering refused a part. Callers decide on this enum, never on the message text.
enum class SasErrorReason {
    MissingField,                  // a field the model needs is absent; fields() lists them
    PerDieElectricalNotLowerable,  // the part is described per die (dies[]), no package-level electrical
    UnsupportedConfiguration,      // a device / configuration this lowering does not model
    PinoutRequired,                // a package pin number was given, but the record has no mechanical.pinout
    PinoutInconsistent,            // the pinout cannot be mapped onto the leaf ports unambiguously
    UnknownPin,                    // the pin is neither a leaf port nor a pin of the record's pinout
    OriginNotSupported             // the fidelity origin does not apply to semiconductors (MKF_MODEL is MAS-only)
};

class SasConversionError : public std::runtime_error {
public:
    SasConversionError(SasErrorReason reason, std::vector<std::string> fields, const std::string& message)
        : std::runtime_error(message), reason_(reason), fields_(std::move(fields)) {}
    SasErrorReason reason() const { return reason_; }
    const std::vector<std::string>& fields() const { return fields_; }
private:
    SasErrorReason reason_;
    std::vector<std::string> fields_;
};

nlohmann::json sas_to_cias(const nlohmann::json& peas,
                           const PEAS::Fidelity& fidelity,
                           const std::string& name = "semiconductor");

// The port names of the leaf sas_to_cias builds for this document (same dispatch).
std::vector<std::string> leaf_ports(const nlohmann::json& peas);

// Map a circuit's pin reference onto a leaf port. A pin that already is a leaf port name is returned as is.
// A package pin designator ('1', '2', '3') is mapped through manufacturerInfo.datasheetInfo.mechanical.pinout
// (pin -> function -> port). Throws SasConversionError: PinoutRequired when the record has no pinout,
// UnknownPin when the pinout has no such pin, PinoutInconsistent when the mapping is not unambiguous.
// Two pins of one function on a dual of IDENTICAL diodes (the two anodes of a commonCathode dual) take
// the numbered ports in ascending pin order (anode1 = the lower designator); the diodes are electrically
// interchangeable, so the order carries no physics.
std::string leaf_port_for_pin(const nlohmann::json& peas, const std::string& pin);

} // namespace SAS
