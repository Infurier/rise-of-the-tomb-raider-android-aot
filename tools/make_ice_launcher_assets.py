#!/usr/bin/env python3
"""Extract the ice-launcher-v2 assets from the four approved concept images.

The concepts (1920x1280, same height as the 2772x1280 phone) are the art:
panel/row ice glass is perspective-straightened (the concepts are slightly
skewed), cleaned of baked text and 9-sliced by Launcher; headings, labels,
icons, chevrons, toggle and hints are keyed out exactly; only finite values
the concepts never show get matched Noto Sans lettering sprites. Nothing
here bakes a button -- every row stays a real Android Button.
Requires Pillow, numpy and Noto Sans Medium/SemiBold.
"""
from PIL import Image, ImageDraw, ImageFont, ImageFilter, ImageEnhance
import numpy as np, os
import sys
# usage: make_ice_launcher_assets.py HOME GRAPHICS CONTROLS OPTIONS [OUTDIR]
C={k:Image.open(sys.argv[i+1]).convert('RGB') for i,k in enumerate(['home','gfx','ctl','opt'])}
OUT=sys.argv[5] if len(sys.argv)>5 else 'android/app/src/main/assets/ice'; os.makedirs(OUT,exist_ok=True)

def keyed(img, thresh=58, gain=3.4, boost=1.12):
    a=np.asarray(img).astype(np.float32)
    lum=a.max(axis=2)
    alpha=np.clip((lum-thresh)*gain,0,255)
    rgb=np.clip(a*boost+8,0,255)
    out=np.dstack([rgb,alpha]).astype(np.uint8)
    im=Image.fromarray(out,'RGBA')
    bbox=im.getchannel('A').point(lambda v:255 if v>24 else 0).getbbox()
    return im.crop(bbox) if bbox else im

def sprite(name,src,box,**kw):
    im=keyed(C[src].crop(box),**kw); im.save(f'{OUT}/{name}.png'); print(name,im.size); return im


def save(im,n): im.save(f'{OUT}/{n}.png'); print(n,im.size); return im
def S(n,src,box,scale=1.0,**kw):
 im=keyed(C[src].crop(box),**kw)
 if scale!=1: im=im.resize((round(im.width*scale),round(im.height*scale)),Image.LANCZOS)
 return save(im,n)
# menu (native ~56px font)
for n,b in [('lbl_start',(262,460,420,522)),('lbl_graphics',(262,595,515,662)),('lbl_controls',(262,728,500,795)),('lbl_options',(262,858,480,928)),('lbl_exit',(262,992,375,1062))]:
 S(n,'home',b,1.08,thresh=62 if n=='lbl_start' else 58)
S('hdr_graphics','gfx',(150,378,478,442),1.15,thresh=55)
S('hdr_controls','ctl',(150,366,482,422),1.15,thresh=70,gain=2.8)
S('hdr_options','opt',(388,382,615,435),1.2,thresh=55)
S('opt_strip','opt',(152,446,815,485),1.0,thresh=52,gain=3.0)
for n,b in [('lbl_resolution',(262,608,520,668)),('lbl_framerate',(262,740,520,798)),('lbl_vulkan',(258,870,535,928)),('lbl_hud',(262,992,380,1052))]:
 S(n,'gfx',b,1.18)
S('lbl_touch','ctl',(238,450,492,500),1.28,thresh=95,gain=2.6)
for n,b in [('lbl_gamepad',(238,542,405,595)),('lbl_customize',(238,635,665,685)),('lbl_popup',(238,728,502,780)),('lbl_reset',(238,820,495,870))]:
 S(n,'ctl',b,1.28)
for n,b in [('lbl_folder',(252,518,515,570)),('lbl_pack',(252,612,645,665)),('lbl_clearcache',(252,812,555,865)),('lbl_exportlog',(252,916,685,972)),('lbl_about',(252,1020,385,1075))]:
 S(n,'opt',b,1.22)
S('lbl_importdrv','opt',(252,710,625,762),1.22,thresh=115,gain=2.4)
S('chev_l','gfx',(182,482,224,538),1.0,thresh=135,gain=2.2)
S('chev_r','gfx',(766,482,808,538),1.0,thresh=135,gain=2.2)
S('arrow_r','ctl',(762,638,798,680),1.1)
S('hint_confirm','home',(162,1122,315,1168),1.15,thresh=42,gain=3.2)
S('hint_back_home','home',(652,1118,772,1162),1.15,thresh=42,gain=3.2)
S('hint_select','gfx',(162,1122,298,1168),1.15,thresh=42,gain=3.2)
S('hint_section','gfx',(392,1122,632,1168),1.15,thresh=42,gain=3.2)
S('hint_back','gfx',(663,1122,772,1168),1.15,thresh=42,gain=3.2)
# icons
icons=[('ic_play','home',(178,458,250,525),70),('ic_gear','home',(172,592,248,665),58),('ic_pad','home',(168,730,258,800),58),
('ic_sliders','home',(168,862,258,930),58),('ic_monitor','gfx',(168,608,252,672),58),('ic_gauge','gfx',(172,738,248,805),58),
('ic_chip','gfx',(168,868,252,935),58),('ic_hud','gfx',(168,992,252,1060),58),('ic_touch','ctl',(158,442,228,505),95),
('ic_pad2','ctl',(152,538,232,600),58),('ic_wrench','ctl',(158,628,228,692),58),('ic_popup','ctl',(158,722,228,785),58),
('ic_reset','ctl',(158,815,228,875),58),('ic_folder','opt',(168,512,242,575),58),('ic_archive','opt',(172,608,238,672),58),
('ic_trash','opt',(175,808,232,872),58),('ic_download','opt',(168,912,242,978),58),('ic_info','opt',(172,1018,238,1082),58),
('ic_chip_cyan','opt',(162,705,242,772),100)]
for n,src,b,t in icons: S(n,src,b,1.0,thresh=t,gain=2.8)
# fonts / matched lettering
SEMI='/usr/share/fonts/truetype/noto/NotoSans-SemiBold.ttf'; MED='/usr/share/fonts/truetype/noto/NotoSans-Medium.ttf'
def text_sprite(s,size=44,color=(224,238,247,255),font=SEMI,glow=True):
 f=ImageFont.truetype(font,size); d=ImageDraw.Draw(Image.new('RGBA',(10,10)))
 bb=d.textbbox((0,0),s,font=f); pad=10
 im=Image.new('RGBA',(bb[2]-bb[0]+pad*2,bb[3]-bb[1]+pad*2),(0,0,0,0)); d=ImageDraw.Draw(im)
 if glow: d.text((pad-bb[0],pad-bb[1]),s,font=f,fill=(70,190,235,90))
 im=im.filter(ImageFilter.GaussianBlur(3)) if glow else im
 d=ImageDraw.Draw(im); d.text((pad-bb[0],pad-bb[1]),s,font=f,fill=color)
 return im
def T(n,s,**kw): return save(text_sprite(s,**kw),n)
for n,s in [('lbl_preset','Preset'),('lbl_removedrv','Remove Custom Driver'),('lbl_copylog','Copy Runtime Log'),('lbl_repo','GitHub Repository')]:
 T(n,s,size=46)
# concept values raw
raw={}
raw['balanced']=keyed(C['gfx'].crop((270,484,475,538)),thresh=90,gain=2.6)
raw['720']=keyed(C['gfx'].crop((594,610,692,668)))
raw['60']=keyed(C['gfx'].crop((596,742,718,795)))
raw['system']=keyed(C['gfx'].crop((580,874,774,920)))
raw['on']=keyed(C['gfx'].crop((595,992,658,1050)))
raw['auto']=keyed(C['ctl'].crop((494,450,590,500)),thresh=95,gain=2.6)
def scaled(im,s): return im.resize((round(im.width*s),round(im.height*s)),Image.LANCZOS)
def combo(n,base,suffix,scale=1.15):
 b=scaled(base,scale); s=text_sprite(suffix,size=33,color=(165,195,214,255),font=MED,glow=False)
 im=Image.new('RGBA',(b.width+s.width+6,max(b.height,s.height)+8),(0,0,0,0))
 im.paste(b,(0,(im.height-b.height)//2),b); im.paste(s,(b.width+4,(im.height-s.height)//2+3),s); return save(im,n)
combo('val_preset_balanced',raw['balanced'],'· 1–3 GB Tex',1.08)
combo('val_res_720',raw['720'],'· 1280 px',1.15)
save(scaled(raw['60'],1.15),'val_fps_60'); save(scaled(raw['system'],1.22),'val_drv_system')
save(scaled(raw['on'],1.15),'val_on'); save(scaled(raw['auto'],1.25),'val_auto')
V=[('val_preset_low','Low · Interlaced'),('val_preset_high','High · 2–4 GB Tex'),('val_res_540','540p · 960 px'),
('val_res_900','900p · 1600 px'),('val_res_1080','1080p · 1920 px'),('val_res_native','Native'),
('val_fps_30','30 FPS · Cooler'),('val_fps_90','90 FPS'),('val_fps_120','120 FPS'),('val_drv_turnip','Bundled Turnip'),
('val_off','Off'),('val_always_on','Always On'),('val_not_connected','Not connected')]
for n,s in V: T(n,s,size=41,color=(205,232,245,255))
# toggle on/off
t=keyed(C['ctl'].crop((704,724,800,782)),thresh=40,gain=3.4); save(scaled(t,1.15),'toggle_on')
im=Image.new('RGBA',(112,58),(0,0,0,0)); d=ImageDraw.Draw(im)
d.rounded_rectangle((3,6,109,52),23,fill=(28,48,66,235),outline=(120,170,200,220),width=2)
d.ellipse((8,10,48,48),fill=(150,180,198,255))
f=ImageFont.truetype(SEMI,24); d.text((56,15),'OFF',font=f,fill=(190,215,230,255)); save(im,'toggle_off')
C['ctl'].crop((142,892,818,1118)).save(f'{OUT}/touch_preview.png')
print('labels done')

def coeffs(src,dst):
 m=[]
 for (x,y),(u,v) in zip(dst,src):
  m.append([x,y,1,0,0,0,-u*x,-u*y]); m.append([0,0,0,x,y,1,-v*x,-v*y])
 A=np.array(m,float); B=np.array([c for p in src for c in p],float)
 return np.linalg.solve(A,B)
def persp(img,quad,w,h):
 # quad TL TR BR BL in source
 return img.transform((w,h),Image.PERSPECTIVE,coeffs(quad,[(0,0),(w,0),(w,h),(0,h)]),Image.BICUBIC)
def chamfer_alpha(im,c):
 m=Image.new('L',im.size,0); d=ImageDraw.Draw(m); w,h=im.size
 d.polygon([(c,0),(w-c,0),(w,c),(w,h-c),(w-c,h),(c,h),(0,h-c),(0,c)],fill=255)
 im=im.convert('RGBA'); im.putalpha(m.filter(ImageFilter.GaussianBlur(1))); return im
def clean(im,band,patch):
 # patch image tiled mirrored into interior
 w,h=im.size; iw,ih=w-2*band,h-2*band
 p=patch.resize((max(60,iw//2),ih),Image.LANCZOS)
 fill=Image.new('RGB',(iw,ih))
 fill.paste(p,(0,0)); fill.paste(p.transpose(Image.FLIP_LEFT_RIGHT),(p.width,0))
 fill=fill.resize((iw,ih))
 # feather edges of fill
 mask=Image.new('L',(iw,ih),255); mask=mask.filter(ImageFilter.GaussianBlur(6))
 im.paste(fill,(band,band),mask); return im

# ROW normal: home Graphics row
r=persp(C['home'],[(140,562),(825,576),(825,688),(140,694)],700,132)
patch=C['home'].crop((540,588,800,678))
r=clean(r,13,patch); r=chamfer_alpha(r,16); r.save(f'{OUT}/row_normal.png')
# ROW focused: controls frost row (extra margin for glow)
f=persp(C['ctl'],[(130,418),(833,432),(833,532),(130,528)],720,118)
patch=C['ctl'].crop((575,445,700,512))
f=clean(f,15,ImageEnhance.Brightness(patch).enhance(0.9)); f=chamfer_alpha(f,18); f.save(f'{OUT}/row_focused.png')

import random
p=persp(C['home'],[(88,358),(867,390),(867,1182),(88,1212)],800,860)
W,H=732,792
grad=Image.new('RGB',(W,H))
for y in range(H):
 t=y/H; grad.paste(tuple(int(a+(b-a)*t) for a,b in zip((16,34,50),(7,16,27))),(0,y,W,y+1))
patch=C['home'].crop((530,585,810,685)).resize((W,H)).filter(ImageFilter.GaussianBlur(18))
inner=Image.blend(grad,patch,0.55)
# faint diagonal glass sheen + frost speckles
ov=Image.new('RGBA',(W,H),(0,0,0,0)); d=ImageDraw.Draw(ov)
d.polygon([(0,180),(W,0),(W,120),(0,420)],fill=(140,200,235,14))
d.polygon([(0,H),(W,H-260),(W,H)],fill=(120,190,230,10))
random.seed(7)
for i in range(500):
 x,y=random.randrange(W),random.randrange(H); r=random.choice([1,1,1,2])
 d.ellipse((x,y,x+r,y+r),fill=(190,230,250,random.randrange(18,70)))
for i in range(60):
 x,y=random.randrange(W),random.randrange(H)
 d.line((x,y,x+random.randrange(10,70),y+random.randrange(-8,10)),fill=(170,220,245,22),width=1)
inner.paste(ov,(0,0),ov)
p.paste(inner,(34,34)); p=chamfer_alpha(p,30); p.save(f'{OUT}/panel.png')
