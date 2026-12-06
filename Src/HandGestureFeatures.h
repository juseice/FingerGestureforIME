#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace HandGesture {

constexpr int kJointCount = 26;
constexpr XrSpaceLocationFlags kValidPose = XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                             XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;

struct Vec3 { double x, y, z; };

inline Vec3 Sub(const Vec3& a, const Vec3& b) { return {a.x-b.x, a.y-b.y, a.z-b.z}; }
inline double Dot(const Vec3& a, const Vec3& b) { return a.x*b.x + a.y*b.y + a.z*b.z; }
inline double Length(const Vec3& a) { return std::sqrt(Dot(a, a)); }

inline bool ExtractHand(const XrHandJointLocationsEXT& locations,
                        std::array<Vec3, kJointCount>& positions) {
    if (!locations.isActive || locations.jointCount != kJointCount || !locations.jointLocations)
        return false;
    for (int i = 0; i < kJointCount; ++i) {
        const auto& joint = locations.jointLocations[i];
        if ((joint.locationFlags & kValidPose) != kValidPose) return false;
        const auto& p = joint.pose.position;
        const auto& q = joint.pose.orientation;
        const double orientationNorm = std::sqrt(double(q.x)*q.x + double(q.y)*q.y +
                                                 double(q.z)*q.z + double(q.w)*q.w);
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z)) return false;
        if (!std::isfinite(orientationNorm) || orientationNorm < 1e-6) return false;
        positions[i] = {p.x, p.y, p.z};
    }
    return true;
}

inline bool ExtractFeatures(const XrHandJointLocationsEXT& left,
                            const XrHandJointLocationsEXT& right,
                            std::array<float, 30>& out) {
    std::array<Vec3, kJointCount> hands[2];
    if (!ExtractHand(left, hands[0]) || !ExtractHand(right, hands[1])) return false;
    // Match pc/gesture_lab.py: left then right; thumb, index, middle, ring,
    // little; and base angle, mean curl angle, reach for each finger.
    constexpr int chains[5][5] = {
        {2, 3, 4, 5, -1}, {6, 7, 8, 9, 10}, {11, 12, 13, 14, 15},
        {16, 17, 18, 19, 20}, {21, 22, 23, 24, 25}};
    constexpr int chainLengths[5] = {4, 5, 5, 5, 5};
    size_t output = 0;
    for (int hand = 0; hand < 2; ++hand) {
        for (int finger = 0; finger < 5; ++finger) {
            const int count = chainLengths[finger];
            std::array<Vec3, 4> bones{};
            double totalLength = 0.0;
            for (int j = 0; j < count - 1; ++j) {
                bones[j] = Sub(hands[hand][chains[finger][j + 1]],
                               hands[hand][chains[finger][j]]);
                const double length = Length(bones[j]);
                if (!(length > 0.0) || !std::isfinite(length)) return false;
                totalLength += length;
            }
            if (!(totalLength > 1e-9) || !std::isfinite(totalLength)) return false;
            std::array<double, 3> angles{};
            for (int j = 0; j < count - 2; ++j) {
                const double denominator = Length(bones[j]) * Length(bones[j + 1]);
                if (!(denominator > 1e-12)) return false;
                const double cosine = std::clamp(Dot(bones[j], bones[j + 1]) / denominator,
                                                 -1.0, 1.0);
                angles[j] = std::acos(cosine) * (180.0 / 3.14159265358979323846);
            }
            const double curl = finger == 0 ? angles[1] : (angles[1] + angles[2]) / 2.0;
            const double reach = Length(Sub(hands[hand][chains[finger][count - 1]],
                                            hands[hand][chains[finger][0]])) / totalLength;
            if (!std::isfinite(angles[0]) || !std::isfinite(curl) || !std::isfinite(reach))
                return false;
            out[output++] = static_cast<float>(angles[0]);
            out[output++] = static_cast<float>(curl);
            out[output++] = static_cast<float>(reach);
        }
    }
    return output == out.size();
}

} // namespace HandGesture
