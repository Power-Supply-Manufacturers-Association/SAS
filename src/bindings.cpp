// PySAS — pybind11 module exposing the SAS->CIAS converter.
#include <pybind11/pybind11.h>
#include <pybind11_json/pybind11_json.hpp>
#include "SasConverter.hpp"
#include "FidelityJson.hpp"

namespace py = pybind11;
using json = nlohmann::json;

PYBIND11_MODULE(PySAS, m) {
    m.doc() = "SAS (semiconductor) -> CIAS leaf converter";
    m.def("sas_to_cias",
          [](const json& peas, const json& fidelity, const json& request, const std::string& name) {
              return SAS::sas_to_cias(peas, PEAS::fidelity_from_json(fidelity), SAS::request_from_json(request),
                                      name);
          },
          py::arg("peas"), py::arg("fidelity"), py::arg("request"), py::arg("name") = "semiconductor",
          "Convert a SAS semiconductor PEAS document to a CIAS leaf. request (required, no defaults): "
          "{\"diodeModel\": \"PIECEWISE_LINEAR\" | \"SPICE_DIODE_CARD\", \"junctionTemperature\": degC (required for DATASHEET lowerings only), "
          "\"cossModel\": \"PIECEWISE_LINEAR_CHARGE\" | \"PIECEWISE_LINEAR_CAPACITANCE\" (required for DATASHEET MOSFETs with a Coss curve only), "
          "\"standIn\": \"DIODE_FORWARD_POINT\" | \"MOSFET_PRINTED_VALUES\" (optional: a diode without a forward curve, from its printed V_F at I_F; "
          "a DATASHEET MOSFET as the VDMOS card from its printed values plus a gate-drain capacitor from its C_rss curve), "
          "\"offState\": {\"kind\": \"open\"} | {\"kind\": \"parallelConductance\", \"conductance\": S} (PIECEWISE_LINEAR only)}.");
}
