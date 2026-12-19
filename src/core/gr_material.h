#pragma once

/**
 * @file gr_material.h
 * @brief Materials and the formulas that turn physical dimensions into frequencies, shared by the
 *        gr.phys.* objects. SI units throughout (callers convert millimetres).
 *
 * References: Fletcher and Rossing, The Physics of Musical Instruments, chapters 2, 3 and 8.
 * The constants are typical handbook values.
 */

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace gramsci::phys {

struct Material {
    const char* name;
    double E;      // Young's modulus (Pa)
    double rho;    // density (kg/m3)
    double nu;     // Poisson's ratio
    double eta;    // loss factor: how much of the energy a mode loses per cycle (sets the decay)
};

inline const std::array<Material, 10>& materials() {
    static const std::array<Material, 10> m = {{
        {"steel",    200e9, 7850, 0.30, 0.0005},
        {"aluminum",  69e9, 2700, 0.33, 0.0010},
        {"brass",    105e9, 8500, 0.34, 0.0010},
        {"bronze",   110e9, 8800, 0.34, 0.0007},
        {"glass",     70e9, 2500, 0.22, 0.0043},
        {"wood",     2.8e9,  420, 0.30, 0.0200},   // spruce, mean of along and across the grain
        {"rosewood",  10e9,  850, 0.30, 0.0070},
        {"acrylic",    3e9, 1190, 0.37, 0.1000},
        {"skin",       4e9, 1390, 0.38, 0.0100},   // Mylar drum head
        {"gold",      79e9, 19300, 0.42, 0.0030},
    }};
    return m;
}

inline int materialIndex(const char* name) {
    if (!name) return -1;
    if (std::strcmp(name, "aluminium") == 0) name = "aluminum";
    if (std::strcmp(name, "mylar") == 0) name = "skin";
    const auto& m = materials();
    for (size_t i = 0; i < m.size(); ++i)
        if (std::strcmp(m[i].name, name) == 0) return static_cast<int>(i);
    return -1;
}

// Decay time (T60, s) of a mode from the loss factor of the material alone
inline double t60FromLoss(double eta, double hz) { return 2.199 / (std::max(1e-6, eta) * std::max(1.0, hz)); }

// ---- strings -------------------------------------------------------------------------------
inline double stringLinearDensity(double diameter, double rho) { return rho * 3.14159265358979 * diameter * diameter / 4.0; }

inline double stringFreq(double length, double tension, double diameter, const Material& m) {
    return std::sqrt(tension / stringLinearDensity(diameter, m.rho)) / (2.0 * length);
}

// Inharmonicity coefficient B: partial n sounds at n f0 sqrt(1 + B n^2)
inline double stringInharmonicity(double length, double tension, double diameter, const Material& m) {
    const double pi = 3.14159265358979;
    return pi * pi * pi * m.E * std::pow(diameter, 4) / (64.0 * tension * length * length);
}

// ---- bars and tubes with free ends ----------------------------------------------------------
// outer diameter and wall thickness; a wall of half the diameter or more is a solid rod
inline double tubeFreq(double length, double diameter, double wall, const Material& m) {
    const double a = 0.5 * diameter;
    const double b = std::max(0.0, a - wall);
    const double gyration = 0.5 * std::sqrt(a * a + b * b);
    return 3.14159265358979 * gyration * std::sqrt(m.E / m.rho) * 3.0112 * 3.0112 / (8.0 * length * length);
}

// ---- plates and membranes -------------------------------------------------------------------
// bending waves in a plate: omega = kappa k^2
inline double plateKappa(double thickness, const Material& m) {
    return thickness * std::sqrt(m.E / (12.0 * m.rho * (1.0 - m.nu * m.nu)));
}

// wave speed of a membrane under a tension in N/m
inline double membraneSpeed(double tension, double thickness, const Material& m) {
    return std::sqrt(tension / (m.rho * thickness));
}

// ---- air columns ----------------------------------------------------------------------------
inline double soundSpeedAt(double celsius) { return 331.3 * std::sqrt(1.0 + celsius / 273.15); }

// closed at one end: quarter wave; open at both: half wave. The open ends add 0.61 radius each.
inline double pipeFreq(double length, double radius, bool closedOneEnd, double c = 343.0) {
    if (closedOneEnd) return c / (4.0 * (length + 0.61 * radius));
    return c / (2.0 * (length + 1.22 * radius));
}

}  // namespace gramsci::phys
