#pragma once

#include <openxr/openxr.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <fcntl.h>
#include <iomanip>
#include <locale>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

// One CSV row per joint, including inactive hands. Disk I/O runs off the XR thread.
class HandRecorder {
public:
    ~HandRecorder() { Stop(); }
    bool Start(const std::string& directory) {
        Stop();
        error_ = false;
        const auto unixMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        int fd = -1;
        for (int suffix = 0; suffix < 100 && fd < 0; ++suffix) {
            path_ = directory + "/hands_" + std::to_string(unixMs) + "_" +
                std::to_string(suffix) + ".csv";
            fd = open(path_.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        }
        if (fd < 0) { error_ = true; return false; }
        file_ = fdopen(fd, "w");
        if (!file_) { close(fd); error_ = true; return false; }
        setvbuf(file_, nullptr, _IOFBF, 256 * 1024);
        fprintf(file_, "frame,xr_time_ns,elapsed_ns,capture_unix_ms,hand,active,joint_id,joint_name,location_flags,pose_valid,radius_m");
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 4; ++c) fprintf(file_, ",m%d%d", r, c);
        fprintf(file_, "\n");
        frame_ = 0;
        firstTime_ = 0;
        stopping_ = false;
        running_ = true;
        worker_ = std::thread([this]() { WriteLoop(); });
        return true;
    }
    void Stop() {
        running_ = false;
        { std::lock_guard<std::mutex> lock(mutex_); stopping_ = true; }
        ready_.notify_one();
        if (worker_.joinable()) worker_.join();
        if (file_) {
            if (fflush(file_) != 0) error_ = true;
            if (fsync(fileno(file_)) != 0) error_ = true;
            if (fclose(file_) != 0) error_ = true;
            file_ = nullptr;
        }
        queue_.clear();
    }
    bool Running() const { return running_; }
    bool Error() const { return error_; }
    const std::string& Path() const { return path_; }
    void Capture(XrTime time, const XrHandJointLocationsEXT& left,
                 const XrHandJointLocationsEXT& right) {
        if (!running_) return;
        if (frame_ == 0) firstTime_ = time;
        const auto unixMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        std::ostringstream rows;
        rows.imbue(std::locale::classic());
        rows << std::setprecision(9);
        const XrHandJointLocationsEXT* hands[] = {&left, &right};
        for (int hand = 0; hand < 2; ++hand) {
            const auto& locations = *hands[hand];
            for (int j = 0; j < XR_HAND_JOINT_COUNT_EXT; ++j) {
                const auto& joint = locations.jointLocations[j];
                const auto flags = locations.isActive ? joint.locationFlags : 0;
                const auto required = XR_SPACE_LOCATION_POSITION_VALID_BIT |
                    XR_SPACE_LOCATION_ORIENTATION_VALID_BIT;
                bool valid = locations.isActive && (flags & required) == required;
                std::array<float, 16> matrix{};
                if (valid) valid = Matrix(joint.pose, matrix);
                rows << frame_ << ',' << time << ',' << time - firstTime_ << ',' << unixMs
                     << ',' << (hand == 0 ? "left" : "right") << ',' << locations.isActive
                     << ',' << j << ',' << Names()[j] << ',' << flags << ',' << valid << ',';
                if (valid && std::isfinite(joint.radius)) rows << joint.radius;
                else rows << "nan";
                for (int k = 0; k < 16; ++k) {
                    rows << ',';
                    if (valid) rows << matrix[k]; else rows << "nan";
                }
                rows << '\n';
            }
        }
        ++frame_;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Never silently discard frames if storage cannot keep up.
            if (queue_.size() >= 120) {
                error_ = true;
                running_ = false;
                stopping_ = true;
            } else queue_.push_back(rows.str());
        }
        ready_.notify_one();
    }
    static bool Matrix(const XrPosef& pose, std::array<float, 16>& m) {
        const auto& q = pose.orientation;
        const auto& p = pose.position;
        const double norm = std::sqrt(double(q.x)*q.x + double(q.y)*q.y +
                                      double(q.z)*q.z + double(q.w)*q.w);
        if (!std::isfinite(norm) || norm < 1e-6 || !std::isfinite(p.x) ||
            !std::isfinite(p.y) || !std::isfinite(p.z)) return false;
        const float x = q.x / norm, y = q.y / norm, z = q.z / norm, w = q.w / norm;
        // Row-major matrix, column-vector multiplication: local point -> LOCAL space.
        m = {1-2*(y*y+z*z), 2*(x*y-z*w), 2*(x*z+y*w), p.x,
             2*(x*y+z*w), 1-2*(x*x+z*z), 2*(y*z-x*w), p.y,
             2*(x*z-y*w), 2*(y*z+x*w), 1-2*(x*x+y*y), p.z,
             0, 0, 0, 1};
        return true;
    }
private:
    static const char* const* Names() {
        static const char* names[] = {"palm", "wrist", "thumb_metacarpal", "thumb_proximal",
            "thumb_distal", "thumb_tip", "index_metacarpal", "index_proximal",
            "index_intermediate", "index_distal", "index_tip", "middle_metacarpal",
            "middle_proximal", "middle_intermediate", "middle_distal", "middle_tip",
            "ring_metacarpal", "ring_proximal", "ring_intermediate", "ring_distal",
            "ring_tip", "little_metacarpal", "little_proximal", "little_intermediate",
            "little_distal", "little_tip"};
        return names;
    }
    void WriteLoop() {
        size_t batches = 0;
        for (;;) {
            std::string rows;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                ready_.wait(lock, [this]() { return stopping_ || !queue_.empty(); });
                if (queue_.empty()) break;
                rows = std::move(queue_.front());
                queue_.pop_front();
            }
            if (fwrite(rows.data(), 1, rows.size(), file_) != rows.size() ||
                (++batches % 30 == 0 && fflush(file_) != 0)) {
                error_ = true;
                running_ = false;
                break;
            }
        }
    }
    FILE* file_ = nullptr;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable ready_;
    std::deque<std::string> queue_;
    std::atomic<bool> running_{false}, error_{false};
    bool stopping_ = true;
    uint64_t frame_ = 0;
    XrTime firstTime_ = 0;
    std::string path_;
};
