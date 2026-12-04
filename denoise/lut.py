"""Rebuilt 16-bit-path host coefficient LUT from SDK RVA 0x19b170.

This is the coefficient generator, not a complete denoiser. Values are signed
32-bit corrections, indexed by previous-current+65536 in the CUDA kernels.
"""
import math
import numpy as np


def coefficient_table(strength):
    strength = float(strength)
    if not math.isfinite(strength) or strength < 0:
        raise ValueError('strength must be finite and nonnegative')
    if strength == 0:
        strength = .1  # Original host explicitly substitutes this at zero.
    if strength >= 255*(1-1e-5):
        raise ValueError('strength reaches non-finite original log domain')
    gamma = math.log(.25) / math.log(1-min(strength,255.)/255.-1e-5)
    out = np.empty(131072,dtype=np.int32)
    for index, numerator in enumerate(range(-131072,131072,2)):
        delta = numerator/512.
        value = math.pow(max(0.,1-abs(delta)/255.),gamma)*256.*delta
        out[index] = round(value)  # lrint under observed default nearest-even mode.
    out[0] = int(strength != 0)
    return out


def coefficient_tables(spatial_luma=2., spatial_chroma=2., temporal_luma=6.):
    values = [float(spatial_luma),float(spatial_chroma),float(temporal_luma)]
    if any(not math.isfinite(v) or v<0 for v in values):
        raise ValueError('parameters must be finite and nonnegative')
    # Original substitutes 0.1 before deriving temporal chroma.
    sy,sc,ty = [v if v != 0 else .1 for v in values]
    tc=(ty*sc)/sy
    return [coefficient_table(v) for v in [sy,ty,sc,tc]]
