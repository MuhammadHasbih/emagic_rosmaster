/**
 * @file square_mecanum_controller.cpp
 * @brief Follows a room boundary and avoids obstacles using the LiDAR scan.
 *
 * The executable keeps a wall on the robot's right, so it can follow the
 * perimeter of an enclosed room. It publishes stamped mecanum velocity
 * commands and stops when fresh LiDAR data is unavailable.
 */

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "geometry_msgs/msg/twist_stamped.hpp"
#include "rclcpp/rclcpp.hpp"
#include "sensor_msgs/msg/laser_scan.hpp"

using namespace std::chrono_literals;

namespace
{
constexpr double kPi = 3.14159265358979323846;
}

class SquareController : public rclcpp::Node
{
public:
  SquareController()
  : Node("square_controller"),
    last_scan_time_(std::chrono::steady_clock::time_point::min()),
    turning_at_corner_(false)
  {
    scan_topic_ = declare_parameter<std::string>("scan_topic", "/scan");
    command_topic_ = declare_parameter<std::string>(
      "command_topic", "/mecanum_drive_controller/cmd_vel");
    target_wall_distance_ = declare_parameter<double>("target_wall_distance", 0.65);
    front_stop_distance_ = declare_parameter<double>("front_stop_distance", 0.70);
    front_clear_distance_ = declare_parameter<double>("front_clear_distance", 0.95);
    forward_speed_ = declare_parameter<double>("forward_speed", 0.18);
    max_lateral_speed_ = declare_parameter<double>("max_lateral_speed", 0.18);
    wall_follow_gain_ = declare_parameter<double>("wall_follow_gain", 0.45);
    heading_gain_ = declare_parameter<double>("heading_gain", 0.45);
    turn_speed_ = declare_parameter<double>("turn_speed", 0.65);
    corner_turn_time_ = declare_parameter<double>("corner_turn_time", 1.8);
    scan_timeout_ = declare_parameter<double>("scan_timeout", 1.0);

    publisher_ = create_publisher<geometry_msgs::msg::TwistStamped>(
      command_topic_, 10);
    scan_subscription_ = create_subscription<sensor_msgs::msg::LaserScan>(
      scan_topic_, rclcpp::SensorDataQoS(),
      std::bind(&SquareController::scan_callback, this, std::placeholders::_1));

    timer_ = create_wall_timer(100ms, std::bind(&SquareController::control, this));

    RCLCPP_INFO(
      get_logger(), "Following the right wall using %s; publishing to %s",
      scan_topic_.c_str(), command_topic_.c_str());
  }

  ~SquareController() override
  {
    publish_stop();
  }

private:
  using Scan = sensor_msgs::msg::LaserScan;
  using Clock = std::chrono::steady_clock;

  void scan_callback(const Scan::SharedPtr scan)
  {
    last_scan_ = scan;
    last_scan_time_ = Clock::now();
  }

  static double normalize_angle(double angle)
  {
    return std::atan2(std::sin(angle), std::cos(angle));
  }

  // Return the median finite range in a sector. Invalid and out-of-range
  // readings are ignored; front collision checks use a separate minimum.
  static double sector_median(
    const Scan & scan, double center_angle, double half_width)
  {
    std::vector<double> values;
    values.reserve(scan.ranges.size());

    for (std::size_t i = 0; i < scan.ranges.size(); ++i) {
      const double angle = scan.angle_min + static_cast<double>(i) * scan.angle_increment;
      if (std::abs(normalize_angle(angle - center_angle)) > half_width) {
        continue;
      }

      const double range = scan.ranges[i];
      if (std::isfinite(range) && range >= scan.range_min && range <= scan.range_max) {
        values.push_back(range);
      }
    }

    if (values.empty()) {
      return std::numeric_limits<double>::infinity();
    }

    const auto middle = values.begin() + static_cast<std::ptrdiff_t>(values.size() / 2);
    std::nth_element(values.begin(), middle, values.end());
    return *middle;
  }

  static double sector_minimum(
    const Scan & scan, double center_angle, double half_width)
  {
    double closest = std::numeric_limits<double>::infinity();
    for (std::size_t i = 0; i < scan.ranges.size(); ++i) {
      const double angle = scan.angle_min + static_cast<double>(i) * scan.angle_increment;
      if (std::abs(normalize_angle(angle - center_angle)) > half_width) {
        continue;
      }

      const double range = scan.ranges[i];
      if (std::isfinite(range) && range >= scan.range_min && range <= scan.range_max) {
        closest = std::min(closest, range);
      }
    }
    return closest;
  }

  void publish(const geometry_msgs::msg::Twist & twist)
  {
    geometry_msgs::msg::TwistStamped command;
    command.header.stamp = now();
    command.twist = twist;
    publisher_->publish(command);
  }

  void publish_stop()
  {
    publish(geometry_msgs::msg::Twist{});
  }

  void control()
  {
    if (!last_scan_ ||
      std::chrono::duration<double>(Clock::now() - last_scan_time_).count() > scan_timeout_)
    {
      publish_stop();
      RCLCPP_WARN_THROTTLE(
        get_logger(), *get_clock(), 3000, "No fresh LiDAR scan; stopping the robot");
      return;
    }

    const Scan & scan = *last_scan_;
    constexpr double sector_half_width = 15.0 * kPi / 180.0;
    const double front = sector_minimum(scan, 0.0, sector_half_width);
    const double right = sector_median(scan, -kPi / 2.0, sector_half_width);
    const double front_right = sector_median(scan, -kPi / 4.0, sector_half_width);

    if (front < front_stop_distance_) {
      if (!turning_at_corner_) {
        turning_at_corner_ = true;
        corner_turn_started_ = Clock::now();
        RCLCPP_INFO(get_logger(), "Obstacle ahead; turning left");
      }
    }

    if (turning_at_corner_) {
      const double turn_elapsed =
        std::chrono::duration<double>(Clock::now() - corner_turn_started_).count();
      if (turn_elapsed < corner_turn_time_ || front < front_clear_distance_) {
        geometry_msgs::msg::Twist twist;
        twist.angular.z = turn_speed_;
        publish(twist);
        return;
      }
      turning_at_corner_ = false;
    }

    if (!std::isfinite(right)) {
      // Search clockwise until a wall is visible to the right, then track it.
      geometry_msgs::msg::Twist twist;
      twist.angular.z = -turn_speed_ * 0.6;
      publish(twist);
      return;
    }

    geometry_msgs::msg::Twist twist;
    twist.linear.x = forward_speed_;

    // A positive Y command moves away from a wall on the right; a negative
    // command closes an excessive gap to it.
    twist.linear.y = std::clamp(
      wall_follow_gain_ * (target_wall_distance_ - right),
      -max_lateral_speed_, max_lateral_speed_);

    // For a parallel wall, a ray at -45 degrees should be farther away than
    // the right-side ray by approximately sqrt(2). Correct heading gently.
    if (std::isfinite(front_right)) {
      const double expected_front_right = right * std::sqrt(2.0);
      twist.angular.z = std::clamp(
        heading_gain_ * (expected_front_right - front_right), -0.35, 0.35);
    }

    publish(twist);
  }

  std::string scan_topic_;
  std::string command_topic_;
  double target_wall_distance_;
  double front_stop_distance_;
  double front_clear_distance_;
  double forward_speed_;
  double max_lateral_speed_;
  double wall_follow_gain_;
  double heading_gain_;
  double turn_speed_;
  double corner_turn_time_;
  double scan_timeout_;

  Scan::SharedPtr last_scan_;
  Clock::time_point last_scan_time_;
  Clock::time_point corner_turn_started_;
  bool turning_at_corner_;

  rclcpp::Publisher<geometry_msgs::msg::TwistStamped>::SharedPtr publisher_;
  rclcpp::Subscription<Scan>::SharedPtr scan_subscription_;
  rclcpp::TimerBase::SharedPtr timer_;
};

int main(int argc, char * argv[])
{
  rclcpp::init(argc, argv);
  auto node = std::make_shared<SquareController>();
  rclcpp::spin(node);
  rclcpp::shutdown();
  return 0;
}
