/**
 * @file src/adaptive_bitrate.h
 * @brief Host-side adaptive bitrate controller.
 *
 * Pure logic: no clock, no network and no encoder in here, so it can be tested and simulated on its own.
 * Based on the loss-driven controller of chezjv/Sunshine, extended with round trip time (queueing delay).
 */
#pragma once

// standard includes
#include <algorithm>
#include <chrono>
#include <deque>
#include <optional>

namespace adaptive_bitrate {
  using clock = std::chrono::steady_clock;
  using ms = std::chrono::milliseconds;

  constexpr ms WINDOW {1000};  ///< Measurement window.
  constexpr ms DECREASE_COOLDOWN {2000};  ///< Minimum time between two cuts.
  constexpr ms FAILED_PROBE_WINDOW {10000};  ///< A cut this soon after an increase marks the increase as a failed probe.
  constexpr ms PROBE_DELAY_MAX {60000};  ///< Longest wait before probing upwards again.
  constexpr ms RTT_HISTORY {60000};  ///< The lowest round trip time of this period is the uncongested baseline.
  constexpr int INCREASE_PERCENT = 20;  ///< Size of an upward step, in percent of the current bitrate.
  constexpr int DELAY_DECREASE_PERCENT = 15;  ///< Size of a cut caused by delay alone.
  constexpr int STEP_KBPS = 500;  ///< Minimum upward step and rounding unit.
  constexpr int LOSSY_FRAMES_PERCENT = 10;  ///< Impaired frames per window, in percent of the framerate, that make it lossy.
  constexpr int LOSSY_PACKETS = 15;  ///< Lost packets per window that make it lossy.
  constexpr int DROPPED_FRAMES = 2;  ///< Frames lost beyond FEC repair per window that trigger an immediate cut.
  constexpr int QUEUE_HIGH_MS = 40;  ///< Queueing delay, above the baseline, that counts as congestion.
  constexpr int QUEUE_SEVERE_MS = 100;  ///< Queueing delay that causes an immediate, larger cut.
  constexpr int SEVERE_DECREASE_PERCENT = 30;  ///< Size of that larger cut.
  constexpr ms LIMIT_MEMORY {90000};  ///< How long the bitrate that last failed is approached with care.
  constexpr int QUEUE_LOW_MS = 20;  ///< The bitrate is not raised above this queueing delay.
  constexpr int QUEUE_WINDOWS = 2;  ///< Consecutive windows above QUEUE_HIGH_MS before a cut.
  constexpr int USELESS_CUTS = 3;  ///< Delay cuts that did not help before the delay is accepted as the new baseline.

  /**
   * @brief Options read from the configuration file.
   */
  struct options_t {
    bool enabled = false;  ///< Whether the controller may change the bitrate.
    int min_percent = 20;  ///< Floor, in percent of the requested bitrate.
    int decrease_percent = 25;  ///< Cut applied after losses, in percent of the current bitrate.
    ms increase_delay {8000};  ///< Clean time required before raising the bitrate.
  };

  /**
   * @brief A bitrate change decided by the controller.
   */
  struct change_t {
    int from_kbps;  ///< Previous bitrate.
    int to_kbps;  ///< New bitrate.
    const char *reason;  ///< Short description for the log.
  };

  /**
   * @brief One controller per streaming session. All methods are called from the control thread.
   */
  class controller_t {
  public:
    controller_t() = default;

    /**
     * @brief Prepare the controller for a new session.
     * @param options Configuration.
     * @param requested_kbps Bitrate requested by the client; never exceeded.
     * @param framerate Framerate requested by the client.
     * @param now Current time.
     */
    controller_t(const options_t &options, int requested_kbps, int framerate, clock::time_point now):
        opt {options},
        requested {requested_kbps},
        current {requested_kbps},
        floor {std::min(requested_kbps, std::max(STEP_KBPS, requested_kbps * options.min_percent / 100))},
        lossy_frames {std::max(2, framerate * LOSSY_FRAMES_PERCENT / 100)},
        probe_delay {options.increase_delay},
        window_start {now},
        last_decrease {now - DECREASE_COOLDOWN},
        last_increase {now - FAILED_PROBE_WINDOW},
        last_trouble {now} {
      opt.enabled = options.enabled && requested_kbps > 0;
    }

    /**
     * @brief Record a frame the client could not receive intact.
     * @param lost_packets Video packets lost for that frame, when known.
     * @param dropped `true` when FEC could not repair the frame.
     * @param now Current time.
     * @return The bitrate change to apply, if any.
     */
    std::optional<change_t> note_loss(int lost_packets, bool dropped, clock::time_point now) {
      if (!opt.enabled) {
        return std::nullopt;
      }
      impaired += 1;
      lost += std::max(0, lost_packets);
      dropped_frames += dropped ? 1 : 0;
      if (dropped && dropped_frames >= DROPPED_FRAMES) {
        return decrease(opt.decrease_percent, "frames lost", now);
      }
      return std::nullopt;
    }

    /**
     * @brief Periodic evaluation, called at least a few times per second.
     * @param rtt_ms Round trip time of the control connection, or 0 when unknown.
     * @param now Current time.
     * @return The bitrate change to apply, if any.
     */
    std::optional<change_t> tick(int rtt_ms, clock::time_point now) {
      if (!opt.enabled) {
        return std::nullopt;
      }
      if (rtt_ms > 0) {
        rtt_sum += rtt_ms;
        rtt_count += 1;
      }
      if (now - window_start < WINDOW) {
        return std::nullopt;
      }

      const bool lossy = impaired >= lossy_frames || lost >= LOSSY_PACKETS || dropped_frames >= DROPPED_FRAMES;
      const int queue = update_queue(now);
      window_start = now;
      impaired = lost = dropped_frames = 0;

      if (lossy) {
        return decrease(opt.decrease_percent, "packet loss", now);
      }

      slow_windows = queue >= QUEUE_HIGH_MS ? slow_windows + 1 : 0;
      if (slow_windows >= QUEUE_WINDOWS || queue >= QUEUE_SEVERE_MS) {
        return delay_cut(queue, now);
      }
      if (queue < QUEUE_HIGH_MS) {
        useless_cuts = 0;
      }

      if (current < requested && queue < QUEUE_LOW_MS && now - last_trouble >= probe_delay && now - last_increase >= probe_delay) {
        // Clean for long enough: probe upwards, and relax the wait after each successful step.
        last_increase = now;
        probe_delay = std::max(opt.increase_delay, probe_delay / 2);
        return apply(next_step(now), "clean link");
      }
      return std::nullopt;
    }

    /// @return `true` when the controller may change the bitrate.
    bool enabled() const {
      return opt.enabled;
    }

    /// @return Bitrate currently wanted, in kbps.
    int current_kbps() const {
      return current;
    }

    /// @return Lowest bitrate the controller may choose, in kbps.
    int floor_kbps() const {
      return floor;
    }

  private:
    /**
     * @brief Close the round trip time window.
     * @return Queueing delay of the window above the baseline, in ms.
     */
    int update_queue(clock::time_point now) {
      if (rtt_count == 0) {
        return 0;
      }
      const int rtt = static_cast<int>(rtt_sum / rtt_count);
      rtt_sum = rtt_count = 0;
      while (!history.empty() && now - history.front().when > RTT_HISTORY) {
        history.pop_front();
      }
      // Kept sorted: the front is always the lowest round trip time of the period.
      while (!history.empty() && history.back().rtt >= rtt) {
        history.pop_back();
      }
      history.push_back({now, rtt});
      return rtt - history.front().rtt;
    }

    /**
     * @brief Cut the bitrate because packets are queueing, unless previous cuts proved useless.
     */
    std::optional<change_t> delay_cut(int queue, clock::time_point now) {
      if (now - last_decrease < DECREASE_COOLDOWN) {
        return std::nullopt;
      }
      useless_cuts = (useless_cuts > 0 && queue * 10 < last_queue * 8) ? 1 : useless_cuts + 1;
      last_queue = queue;
      if (useless_cuts > USELESS_CUTS) {
        // The path itself became longer (other antenna, other route): our bitrate is not the cause.
        history.clear();
        useless_cuts = slow_windows = 0;
        return std::nullopt;
      }
      return decrease(queue >= QUEUE_SEVERE_MS ? SEVERE_DECREASE_PERCENT : DELAY_DECREASE_PERCENT, "delay", now);
    }

    /**
     * @brief Cut the bitrate, at most once per cooldown period.
     */
    std::optional<change_t> decrease(int percent, const char *reason, clock::time_point now) {
      last_trouble = now;
      if (now - last_decrease < DECREASE_COOLDOWN) {
        return std::nullopt;
      }
      if (last_increase > last_decrease && now - last_increase < FAILED_PROBE_WINDOW) {
        probe_delay = std::min(PROBE_DELAY_MAX, probe_delay * 2);
      }
      if (limit == 0 || now - last_decrease > FAILED_PROBE_WINDOW) {
        // Cuts that follow each other belong to one bad moment: only the first tells where the limit was.
        limit = current;
      }
      last_decrease = now;
      return apply(current * (100 - percent) / 100, reason);
    }

    /**
     * @brief Upward step: large far from the bitrate that last failed, small when close to it.
     */
    int next_step(clock::time_point now) const {
      const int step = std::max(current + STEP_KBPS, current * (100 + INCREASE_PERCENT) / 100);
      if (limit == 0 || now - last_decrease > LIMIT_MEMORY) {
        return step;
      }
      return std::max(current + STEP_KBPS, std::min(step, limit * 85 / 100));
    }

    /**
     * @brief Round and clamp a target, and report it when it differs from the current bitrate.
     */
    std::optional<change_t> apply(int kbps, const char *reason) {
      kbps = std::clamp(kbps / STEP_KBPS * STEP_KBPS, floor, requested);
      if (kbps == current) {
        return std::nullopt;
      }
      const change_t change {current, kbps, reason};
      current = kbps;
      return change;
    }

    struct rtt_sample_t {
      clock::time_point when;
      int rtt;
    };

    options_t opt;
    int requested = 0;
    int current = 0;
    int floor = 0;
    int limit = 0;  ///< Bitrate in use when the last cut happened.
    int lossy_frames = 6;
    ms probe_delay {8000};
    clock::time_point window_start;
    clock::time_point last_decrease;
    clock::time_point last_increase;
    clock::time_point last_trouble;
    int impaired = 0;
    int dropped_frames = 0;
    int lost = 0;
    long rtt_sum = 0;
    long rtt_count = 0;
    std::deque<rtt_sample_t> history;
    int slow_windows = 0;
    int useless_cuts = 0;
    int last_queue = 0;
  };
}  // namespace adaptive_bitrate
