#!/usr/bin/env python3
"""Convert actual linear RGBA8 captures to lossless sRGB candidate PNGs."""
import argparse
from pathlib import Path
from golden import png
p=argparse.ArgumentParser(); p.add_argument('session',type=Path);p.add_argument('--output',type=Path,default=Path('pkg/clim/evidence/m10'));a=p.parse_args()
a.output.mkdir(parents=True,exist_ok=True)
lut=bytes(round(255*(12.92*x/255 if x/255<=.0031308 else 1.055*(x/255)**(1/2.4)-.055)) for x in range(256))
def save(name,w,h,pixels):
    b=bytearray(pixels);assert len(b)==w*h*4,(name,len(b),w,h)
    for i in range(3): b[i::4]=bytes(b[i::4]).translate(lut)
    (a.output/(name+'.png')).write_bytes(png(w,h,b))
    return b
for f in sorted((a.session/'src').glob('ui-*.rgba')):
    name=f.stem
    if name.endswith('-bottom'):continue
    if name.endswith('-top'):
        bottom=f.with_name(name.removesuffix('-top')+'-bottom.rgba')
        name=name.removesuffix('-top');w,h=(1920,1200) if 'fractional' in name else (2560,1600)
        pixels=f.read_bytes()+bottom.read_bytes()
    else:
        w,h=(1400,1000) if name=='ui-workbench-capture' else (256,128) if name=='ui-authored' else (800,600) if '800' in name else (1024,640) if '1024' in name else (1280,800)
        pixels=f.read_bytes()
    rgba=save(name,w,h,pixels)
    if name=='ui-bevel-2':
        for label,x,y,cw,ch in [('button-states',420,1100,1320,90),('title-tab',10,8,720,64),('fields',1500,320,800,350),('focus-borders',1040,1100,220,90)]:
            cropped=b''.join(rgba[(yy*w+x)*4:(yy*w+x+cw)*4] for yy in range(y,y+ch))
            (a.output/('crop-'+label+'.png')).write_bytes(png(cw,ch,cropped))
    if name=='ui-Collections':
        for label,x,y,cw,ch in [('table-header',210,155,1045,65),('scrollbar',1238,184,25,385)]:
            cropped=b''.join(rgba[(yy*w+x)*4:(yy*w+x+cw)*4] for yy in range(y,y+ch))
            (a.output/('crop-'+label+'.png')).write_bytes(png(cw,ch,cropped))
    if name=='ui-selection':
        x,y,cw,ch=745,160,500,35
        cropped=b''.join(rgba[(yy*w+x)*4:(yy*w+x+cw)*4] for yy in range(y,y+ch))
        (a.output/'crop-field-selection.png').write_bytes(png(cw,ch,cropped))
for i,theme in enumerate(['wireframe','bevel','workshop']):
    f=a.session/'src'/f'm10-world-{i}.rgba'
    if f.exists():
        save('workbench-'+theme,1400,1000,f.read_bytes())
print('Candidate captures:'  ,a.output.resolve())
