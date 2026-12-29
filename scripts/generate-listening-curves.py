# SPDX-License-Identifier: GPL-3.0-or-later
"""Offline YourRack low-volume reference EQ assets; no live settings or audio IO.

Coefficient data derived from PyDSM iso226.py, Copyright (c) 2013 Sergio
Callegari, GPL-3.0-or-later; see assets/listening-curves/README.md.
This independent stdlib implementation explicitly models ISO226:2003,
not the changed2023 edition and not an individual listener calibration.
"""
from pathlib import Path
import argparse,json,math

F=(20,25,31.5,40,50,63,80,100,125,160,200,250,315,400,500,630,800,1000,1250,1600,2000,2500,3150,4000,5000,6300,8000,10000,12500)
A=(.532,.506,.480,.455,.432,.409,.387,.367,.349,.330,.315,.301,.288,.276,.267,.259,.253,.250,.246,.244,.243,.243,.243,.242,.242,.245,.254,.271,.301)
U=(-31.6,-27.2,-23.,-19.1,-15.9,-13.,-10.3,-8.1,-6.2,-4.5,-3.1,-2.,-1.1,-.4,0.,.3,.5,0.,-2.7,-4.1,-1.,1.7,2.5,1.2,-2.1,-7.1,-11.2,-10.7,-3.1)
T=(78.5,68.7,59.5,51.1,44.,37.5,31.5,26.5,22.1,17.9,14.4,11.4,8.6,6.2,4.4,3.,2.2,2.4,3.5,1.7,-1.3,-4.2,-6.,-5.4,-1.5,6.,12.6,13.9,12.3)
# The80->50phon candidate is excluded after a high-rate linear-phase fidelity refusal.
PROFILES=(('low-volume-light',70,60),('low-volume-medium',80,60))

def contour(phon):
    if not math.isfinite(phon) or not 20<=phon<=80:raise ValueError('Reference model restricted to20..80phon')
    return tuple(10/a*math.log10(4.47e-3*(10**(.025*phon)-1.15)+(0.4*10**((t+u)/10-9))**a)-u+94 for a,u,t in zip(A,U,T))

def curve(reference,listening):
    if listening>reference:raise ValueError('This product preset is for quieter listening')
    delta=tuple(lo-hi for lo,hi in zip(contour(listening),contour(reference)))
    values=tuple(v-delta[F.index(1000)] for v in delta)
    return tuple(zip(F+(20000,),values+(values[-1],)))

def write_assets(destination,preamps=None):
    destination=Path(destination);destination.mkdir(parents=True,exist_ok=True)
    if preamps is not None and set(preamps)!={name for name,_,_ in PROFILES}:
        raise ValueError('Explicit preamps must name exactly the delivered profiles')
    if any((destination/(name+'.txt')).exists() for name,_,_ in PROFILES):
        raise FileExistsError('Use a new output directory; existing curve files are preserved')
    result=[]
    for name,ref,listen in PROFILES:
        points=curve(ref,listen)
        preamp=(preamps or {}).get(name,-math.ceil((max(v for _,v in points)+1)*100)/100)
        if not math.isfinite(preamp) or not -24<=preamp<=0:raise ValueError('Unsupported preamp; no silently clipped setting')
        text=(f'# YourRack / low-volume reference / {ref} -> {listen} phon model\n'
              '# ISO226:2003 population pure-tone reference, not measured listening SPL.\n'
              '# PyDSM coefficient data: Copyright (c)2013 Sergio Callegari; GPL-3.0-or-later.\n'
              '# Above12500Hz: endpoint hold. Static EQ only; see README.md.\n'
              f'Preamp: {preamp:.2f} dB\nGraphicEQ: '+ '; '.join(f'{f:g} {v:.12f}' for f,v in points)+'\n')
        (destination/(name+'.txt')).write_text(text,encoding='utf-8',newline='\n')
        result.append(dict(id=name,referencePhon=ref,listeningPhon=listen,preampDb=preamp,points=points))
    return result

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output',type=Path)
    parser.add_argument('--preamps',type=Path,help='Explicit validated per-profile preamp JSON; never reads live preferences')
    args=parser.parse_args()
    preamps=json.loads(args.preamps.read_text(encoding='utf-8')) if args.preamps else None
    print(json.dumps(write_assets(args.output,preamps),indent=2))
