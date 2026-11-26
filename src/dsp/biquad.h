// RBJ "Audio EQ Cookbook" biquads, transposed direct form II.
#pragma once
#include "common.h"

namespace qs {

struct Biquad {
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1 = 0, z2 = 0;

    void reset() { z1 = z2 = 0; }
    inline float process(float x) {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
    void setIdentity() { b0 = 1; b1 = b2 = a1 = a2 = 0; }

    void lowpass(double fs, double f, double q) {
        double c, s, al; prep(fs, f, q, c, s, al);
        set((1 - c) / 2, 1 - c, (1 - c) / 2, 1 + al, -2 * c, 1 - al);
    }
    void highpass(double fs, double f, double q) {
        double c, s, al; prep(fs, f, q, c, s, al);
        set((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + al, -2 * c, 1 - al);
    }
    // Band-pass with 0 dB peak gain.
    void bandpass(double fs, double f, double q) {
        double c, s, al; prep(fs, f, q, c, s, al);
        set(al, 0, -al, 1 + al, -2 * c, 1 - al);
    }
    void peak(double fs, double f, double q, double db) {
        double c, s, al; prep(fs, f, q, c, s, al);
        const double A = std::pow(10.0, db / 40.0);
        set(1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A);
    }
    void lowShelf(double fs, double f, double db, double slope = 1.0) {
        const double A = std::pow(10.0, db / 40.0);
        const double w = 2 * kPiD * clampf(fs, f) / fs, c = std::cos(w), s = std::sin(w);
        const double al = s / 2 * std::sqrt((A + 1 / A) * (1 / slope - 1) + 2), sa = 2 * std::sqrt(A) * al;
        set(A * ((A + 1) - (A - 1) * c + sa), 2 * A * ((A - 1) - (A + 1) * c), A * ((A + 1) - (A - 1) * c - sa),
            (A + 1) + (A - 1) * c + sa, -2 * ((A - 1) + (A + 1) * c), (A + 1) + (A - 1) * c - sa);
    }
    void highShelf(double fs, double f, double db, double slope = 1.0) {
        const double A = std::pow(10.0, db / 40.0);
        const double w = 2 * kPiD * clampf(fs, f) / fs, c = std::cos(w), s = std::sin(w);
        const double al = s / 2 * std::sqrt((A + 1 / A) * (1 / slope - 1) + 2), sa = 2 * std::sqrt(A) * al;
        set(A * ((A + 1) + (A - 1) * c + sa), -2 * A * ((A - 1) + (A + 1) * c), A * ((A + 1) + (A - 1) * c - sa),
            (A + 1) - (A - 1) * c + sa, 2 * ((A - 1) - (A + 1) * c), (A + 1) - (A - 1) * c - sa);
    }

private:
    static double clampf(double fs, double f) { return f < 1.0 ? 1.0 : (f > 0.49 * fs ? 0.49 * fs : f); }
    static void prep(double fs, double f, double q, double& c, double& s, double& al) {
        const double w = 2 * kPiD * clampf(fs, f) / fs;
        c = std::cos(w); s = std::sin(w); al = s / (2 * (q > 1e-3 ? q : 1e-3));
    }
    void set(double B0, double B1, double B2, double A0, double A1, double A2) {
        b0 = (float)(B0 / A0); b1 = (float)(B1 / A0); b2 = (float)(B2 / A0);
        a1 = (float)(A1 / A0); a2 = (float)(A2 / A0);
    }
};

} // namespace qs
