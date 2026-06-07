# Bouncing Ball Prediction — QFV spec example
# Run with:  python spectra.py predict examples/bouncing_ball.sp

# Current state from sensor/camera
var pos_x = 5.0
var pos_y = 3.0
var vel_x = 1.5
var vel_y = 2.0

# Uncertain physical parameter — different for every particle
super bounce_coeff = gaussian(center: 0.8, spread: 0.05)

# Predict 5 seconds ahead, simulating every 50ms
predict 5 seconds, step 0.05:
    pos_x = pos_x + vel_x * dt
    pos_y = pos_y + vel_y * dt
    vel_y = vel_y - 9.81 * dt

    if pos_y < 0:
        pos_y = 0
        vel_y = -vel_y * bounce_coeff

# Render the probability cloud
show pos_x, pos_y as "bouncing_ball"
