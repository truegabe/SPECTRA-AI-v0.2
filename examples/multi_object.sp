# Multi-object behavior prediction example.
#
# Three object types, each with different dimension groups:
#   Ball     — kinematic + state (uncertain bounce coefficient)
#   Wanderer — kinematic + intent (where is it going?)
#   Car      — kinematic + intent (will it turn?)
#
# Run with:
#   python compiler/cli.py predict examples/multi_object.sp

object Ball:
    dimensions:
        kinematic: pos_x = 100.0, pos_y = 50.0, vel_x = 180.0, vel_y = 0.0
        state: bounce_coeff = gaussian(center: 0.75, spread: 0.08)
    predict 3 seconds, step 0.05:
        vel_y = vel_y + 980.0 * dt
        pos_x = pos_x + vel_x * dt
        pos_y = pos_y + vel_y * dt
        if pos_y > 565:
            pos_y = 565
            vel_y = -vel_y * bounce_coeff
        if pos_x < 15:
            pos_x = 15
            vel_x = vel_x * bounce_coeff
        if pos_x > 625:
            pos_x = 625
            vel_x = -vel_x * bounce_coeff

object Wanderer:
    dimensions:
        kinematic: pos_x = 320.0, pos_y = 240.0, speed = 80.0, heading = 0.0
        intent: direction = discrete(forward: 0.60, turn_left: 0.20, turn_right: 0.20)
    predict 3 seconds, step 0.05:
        if direction == "turn_left":
            heading = heading - 1.2 * dt
        if direction == "turn_right":
            heading = heading + 1.2 * dt
        pos_x = pos_x + speed * cos(heading) * dt
        pos_y = pos_y + speed * sin(heading) * dt

object Car:
    dimensions:
        kinematic: pos_x = 500.0, pos_y = 150.0, speed = 160.0, heading = 1.57
        intent: lane = discrete(straight: 0.70, turn_left: 0.15, turn_right: 0.15)
    predict 3 seconds, step 0.05:
        if lane == "turn_left":
            heading = heading - 0.5 * dt
        if lane == "turn_right":
            heading = heading + 0.5 * dt
        pos_x = pos_x + speed * cos(heading) * dt
        pos_y = pos_y + speed * sin(heading) * dt

show Ball as "ball"
show Wanderer as "wanderer"
show Car as "car"
