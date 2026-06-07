# riemann.sp -- Stochastic Riemann Problem (Burgers equation)
# SIGMA Engine -- Stochastic Inference and Generative Motion Analysis
#
# Models uncertainty in:
#   - Initial state measurements (eps_L, eps_R)
#   - Wave type near threshold (bias term)
#   - Viscosity / entropy regularization (visc)
#
# State variables track wave front and fan edge positions.
# Python reconstructs the full spatial profile from these.

var x_shock   = 0.0     # shock front position
var x_fan_L   = 0.0     # rarefaction fan left  edge
var x_fan_R   = 0.0     # rarefaction fan right edge
var u_L_eff   = 1.0     # effective left  state (after noise)
var u_R_eff   = 0.3     # effective right state (after noise)
var t_now     = 0.0     # elapsed time

# Per-particle uncertainty in initial states
super eps_L = gaussian(center: 0.0, spread: 0.08)
super eps_R = gaussian(center: 0.0, spread: 0.06)

# Viscosity uncertainty -- controls which entropy solution is selected
# near the shock/rarefaction threshold
super visc   = gaussian(center: 0.01, spread: 0.006)

# Small bias in shock speed -- models competing physical mechanisms
# (capillarity vs viscosity vs diffusion)
super s_bias = gaussian(center: 0.0,  spread: 0.03)

predict 1.0 seconds, step 0.01:
    t_now = t_now + dt

    # Effective initial states for this particle
    u_L_eff = 1.0 + eps_L
    u_R_eff = 0.3 + eps_R

    # Shock speed (Rankine-Hugoniot) with physical uncertainty
    s = (u_L_eff + u_R_eff) / 2.0 + s_bias + visc * (u_L_eff - u_R_eff)

    # Wave front positions
    x_shock = s * t_now
    x_fan_L = u_L_eff * t_now
    x_fan_R = u_R_eff * t_now

show x_shock, x_fan_L, x_fan_R, u_L_eff, u_R_eff as "riemann_cloud"
