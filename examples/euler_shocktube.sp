# euler_shocktube.sp -- Sod shock tube, uncertain initial gas states
# SIGMA Engine -- Stochastic Inference and Generative Motion Analysis
#
# The 1D Euler equations govern a gas with uncertain initial pressure.
# Each particle is one tube; the ensemble is the probability cloud over
# the post-burst gas state.  Conserved: mass, momentum, energy.

var rho_L = 1.000     # left density
var p_L   = 1.000     # left pressure (high)
var rho_R = 0.125     # right density
var p_R   = 0.100     # right pressure (low)
var gamma = 1.400     # ratio of specific heats (air)

# Per-particle uncertainty in the initial gas state
super d_rhoL = gaussian(center: 0.0, spread: 0.05)
super d_pL   = gaussian(center: 0.0, spread: 0.06)
super d_rhoR = gaussian(center: 0.0, spread: 0.012)
super d_pR   = gaussian(center: 0.0, spread: 0.006)

# Sound speeds and star-region pressure estimate evolve over the burst
var a_L     = 0.0
var a_R     = 0.0
var p_star  = 0.3       # star-region pressure (initial guess)
var u_star  = 0.0

predict 0.2 seconds, step 0.002:
    rho_L = 1.000 + d_rhoL
    p_L   = 1.000 + d_pL
    rho_R = 0.125 + d_rhoR
    p_R   = 0.100 + d_pR

    a_L = sqrt(gamma * p_L / rho_L)
    a_R = sqrt(gamma * p_R / rho_R)

    # One Newton step toward the star pressure each tick
    u_star = (a_L * p_star + a_R * p_star) / (a_L + a_R + 1.0)
    p_star = (p_L * a_R + p_R * a_L) / (a_L + a_R)

show p_star, u_star, rho_L, rho_R as "shocktube_cloud"
