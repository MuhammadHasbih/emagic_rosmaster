#!/bin/bash

exec ros2 run teleop_twist_keyboard teleop_twist_keyboard --ros-args \
  --remap cmd_vel:=/diff_drive_controller/cmd_vel \
  -p stamped:=true -p use_sim_time:=true -p speed:=0.12 -p turn:=0.35
