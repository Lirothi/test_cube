"""The colours of sea water by its type, for the ocean's render keys (docs/agents/lighting.md, "The Water Body's Colour").

    python tools/water_color.py [chl ...]           the table: reflectance, body colour, transmittance by depth
    python tools/water_color.py --keys <chl>        the level's ocean.render keys for that water, as JSON

A water type is its chlorophyll content in mg/m3 (Case 1 water: the open sea, where the colour follows the plankton):
0.03 the clearest gyres, 0.1 the open tropical ocean, 0.3 the open temperate ocean, 1 a productive coast, 3 a bloom.

The engine's "Water Type" knob (sources/ocean/OceanWaterType.cpp, `ocean.chlorophyll`) is this file in C++, and
tools/inspector_regression.cpp holds its colours to the ones printed here: a number changed here is changed there.

What comes out, in linear sRGB:
  body   pi x Rrs, the water's diffuse reflectance seen from above -- deepScatterColor (+ diffuseColor, if it is to keep
         a share): the shader multiplies it by the irradiance that entered the water over pi.
  crest  the transmittance over 4 m of this water -- sssColor, the light through a crest at the mean level (its top
         takes the fourth root: 1 m).
  keys   the transmittance at exp(-path / absorptionDepthScale) = each key's position -- absorptionColors.

Every number's source:
  a_w      Pope & Fry 1997, pure water absorption (omlc.org/spectra/water/data/pope97.txt, 1/cm there)
  A_chl    Prieur & Sathyendranath 1981, chlorophyll-specific absorption normalised at 440 nm (omlc .../prieur81.txt)
  IOPs     Ocean Optics Web Book, "Classic IOP model for Case 1 water":
             a   = a_w + 0.06 A_chl Chl^0.65 + 0.2 (0.06 Chl^0.65) exp(-0.014 (l - 440))
             b_p = 0.30 Chl^0.62 (550 / l),  B_p = 0.01 (0.78 - 0.42 log10 Chl)   (Ulloa et al. 1994)
  b_w      Morel 1974, pure sea water: 0.00288 (l / 500)^-4.32 1/m, half of it backwards
  Rrs      Lee et al. (QAA v6, IOCCG): u = bb / (a + bb), rrs = 0.089 u + 0.1245 u^2, Rrs = 0.52 rrs / (1 - 1.7 rrs)
  control  NASA OC4 v6 reads a chlorophyll back from the model's own Rrs: within 2x of what went in, 0.03 .. 3
  CIE      Wyman, Sloan, Shirley 2013, the multi-lobe fit of the 1931 colour matching functions (a flat spectrum
           sums to 106.6 / 106.9 / 106.3 against the tables' 106.9)
"""
import json
import math
import sys

import numpy as np

WL = np.arange(400.0, 701.0, 10.0)
A_W = 100.0 * np.array([0.0000663, 0.0000473, 0.0000454, 0.0000495, 0.0000635, 0.0000922, 0.0000979, 0.000106,
                        0.000127, 0.00015, 0.000204, 0.000325, 0.000409, 0.000434, 0.000474, 0.000565, 0.000619,
                        0.000695, 0.000896, 0.001351, 0.002224, 0.002644, 0.002755, 0.002916, 0.003108, 0.0034,
                        0.0041, 0.00439, 0.00465, 0.00516, 0.00624])
A_CHL = np.array([0.687, 0.828, 0.913, 0.973, 1.000, 0.944, 0.917, 0.870, 0.798, 0.750, 0.668, 0.618, 0.528, 0.474,
                  0.416, 0.357, 0.294, 0.276, 0.291, 0.282, 0.236, 0.252, 0.276, 0.317, 0.334, 0.356, 0.441, 0.595,
                  0.502, 0.329, 0.215])
B_W = 0.00288 * (WL / 500.0) ** -4.32


def lobe(l, mu, s1, s2):
    return np.exp(-0.5 * ((l - mu) * np.where(l < mu, s1, s2)) ** 2)


def cmf(l):
    x = 1.056 * lobe(l, 599.8, 0.0264, 0.0323) + 0.362 * lobe(l, 442.0, 0.0624, 0.0374) \
        - 0.065 * lobe(l, 501.1, 0.0490, 0.0382)
    y = 0.821 * lobe(l, 568.8, 0.0213, 0.0247) + 0.286 * lobe(l, 530.9, 0.0613, 0.0322)
    z = 1.217 * lobe(l, 437.0, 0.0845, 0.0278) + 0.681 * lobe(l, 459.0, 0.0385, 0.0725)
    return np.stack([x, y, z])


XYZ_TO_SRGB = np.array([[3.2406, -1.5372, -0.4986], [-0.9689, 1.8758, 0.0415], [0.0557, -0.2040, 1.0570]])
FINE = np.arange(400.0, 700.5, 1.0)
CMF = cmf(FINE)
WHITE = XYZ_TO_SRGB @ CMF.sum(axis=1)  # a flat reflector under a flat light: the white each channel is divided by


def to_rgb(spectrum):
    """A reflectance (or transmittance) spectrum on WL -> linear sRGB, white = (1, 1, 1)."""
    fine = np.interp(FINE, WL, spectrum)
    return (XYZ_TO_SRGB @ (CMF * fine).sum(axis=1)) / WHITE


def iops(chl):
    """Absorption and backscatter of the water, 1/m on WL."""
    a_p = 0.06 * A_CHL * chl ** 0.65
    a_cdom = 0.2 * (0.06 * chl ** 0.65) * np.exp(-0.014 * (WL - 440.0))
    b_p = 0.30 * chl ** 0.62 * (550.0 / WL)
    return A_W + a_p + a_cdom, 0.5 * B_W + 0.01 * (0.78 - 0.42 * math.log10(chl)) * b_p


def rrs(a, bb):
    """The remote-sensing reflectance above the surface, 1/sr."""
    u = bb / (a + bb)
    below = 0.089 * u + 0.1245 * u * u
    return 0.52 * below / (1.0 - 1.7 * below)


def oc4(r):
    at = lambda l: float(np.interp(l, WL, r))
    x = math.log10(max(at(443.0), at(489.0), at(510.0)) / at(555.0))
    return 10.0 ** (0.3272 - 2.9940 * x + 2.7218 * x * x - 1.2259 * x ** 3 - 0.5683 * x ** 4)


def preset(chl, positions=(0.0, 0.2, 0.666, 1.0), depth_scale=10.0, crest_path=4.0):
    """A water type as the engine's colours. A key at position 0 is black: no bed through an endless path."""
    a, bb = iops(chl)
    k = a + bb
    clamp = lambda v: [float(max(c, 0.0)) for c in v]
    keys = [[0.0, 0.0, 0.0] if t <= 0.0 else clamp(to_rgb(np.exp(-k * (-depth_scale * math.log(t)))))
            for t in positions]
    return {'chl': chl, 'body': clamp(to_rgb(math.pi * rrs(a, bb))), 'crest': clamp(to_rgb(np.exp(-k * crest_path))),
            'keys': keys, 'positions': list(positions), 'depthScale': depth_scale}


def settings(p, diffuse_share=0.0):
    """The preset as a --set / set_settings string (the gradient's first four keys, at the positions they have)."""
    out = []
    for stem, colour in (('deepScatter', [c * (1.0 - diffuse_share) for c in p['body']]),
                         ('diffuse', [c * diffuse_share / 0.9 for c in p['body']]), ('sss', p['crest'])):
        out += ['ocean.%s%s:%.5f' % (stem, ch, v) for ch, v in zip('RGB', colour)]
    for i, key in enumerate(p['keys']):
        out += ['ocean.absorption%d%s:%.5f' % (i, ch, v) for ch, v in zip('RGB', key)]
    return ';'.join(out)


def fmt(v):
    return '(' + ', '.join('%.4f' % c for c in v) + ')'


def table(chls):
    for chl in chls:
        a, bb = iops(chl)
        r = rrs(a, bb)
        at = lambda l: float(np.interp(l, WL, r))
        p = preset(chl)
        print('\nChl %.2f mg/m3   OC4 reads it back as %.3f' % (chl, oc4(r)))
        print('  Rrs 443 %.5f  490 %.5f  555 %.5f  670 %.5f 1/sr' % (at(443), at(490), at(555), at(670)))
        print('  body %s   luminance %.4f     crest %s' % (fmt(p['body']), float(np.dot(
            [0.2126, 0.7152, 0.0722], p['body'])), fmt(p['crest'])))
        k = a + bb
        for d in (1.0, 2.0, 4.0, 8.0, 16.0, 32.0):
            t = np.maximum(to_rgb(np.exp(-k * d)), 1e-6)
            print('    through %4.0f m: T %s   K_rgb %s' % (d, fmt(t), fmt(-np.log(t) / d)))


def main():
    args = sys.argv[1:]
    if args and args[0] == '--keys':
        p = preset(float(args[1]))
        four = lambda c, w: [round(v, 6) for v in c] + [w]
        print(json.dumps({'deepScatterColor': four(p['body'], 1.0), 'diffuseColor': [0.0, 0.0, 0.0, 1.0],
                          'sssColor': four(p['crest'], 1.0), 'absorptionDepthScale': p['depthScale'],
                          'absorptionColors': [four(k, t) for k, t in zip(p['keys'], p['positions'])]}, indent=2))
        print('set_settings:', settings(p), file=sys.stderr)
        return
    table([float(c) for c in args] or [0.03, 0.1, 0.3, 1.0, 3.0])


if __name__ == '__main__':
    main()
