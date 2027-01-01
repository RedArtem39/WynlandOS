# WynlandOS - the mascot: a pixel-art manul (Pallas's cat), 64x64.
#   python3 tools/site/manul.py OUT          manul_64.png, manul_512.png, manul_idle.gif
#   python3 tools/site/manul.py OUT sleep    manul-sleep.png and .gif: the head down on the tail
#   python3 tools/site/manul.py OUT newyear  mascot-ny and manul-sleep-ny, .png and .gif: both in a red hat
import math, sys
from PIL import Image
W=H=64
P={'ol':(16,20,44),'dd':(56,58,74),'d':(92,94,110),'m':(136,138,150),'l':(178,180,188),'hl':(212,214,220),'w':(238,240,246),
   'sd':(22,46,150),'sm':(40,92,226),'sl':(96,166,250),'sh':(196,230,255),
   'eye':(214,196,70),'eyed':(156,138,38),'pup':(18,16,20),'nose':(150,108,112),'nosed':(52,40,44),'pink':(214,150,160),
   'rl':(244,88,84),'r':(214,40,52),'rd':(150,20,44)}
def ell(cx,cy,rx,ry): return lambda x,y: ((x-cx)/rx)**2+((y-cy)/ry)**2-1
def tri(a,b,c):
    def f(x,y):
        def s(p,q,r): return (p[0]-r[0])*(q[1]-r[1])-(q[0]-r[0])*(p[1]-r[1])
        d1,d2,d3=s((x,y),a,b),s((x,y),b,c),s((x,y),c,a)
        return -1 if not(((d1<0)or(d2<0)or(d3<0)) and ((d1>0)or(d2>0)or(d3>0))) else 1
    return f
def shade(cx,cy,rx,ry,hi=1.0):
    def s(x,y):
        nx,ny=(x-cx)/rx,(y-cy)/ry
        v=0.55-0.5*(nx*0.55+ny*0.8)+0.2*(1-nx*nx-ny*ny)
        v*=hi
        return 'hl' if v>0.98 else 'l' if v>0.66 else 'm' if v>0.32 else 'd'
    return s
def render(fr,wind=0.0,yawn=0.0,squint=0.0,sleep=False,hat=False):
    ph=fr/24*2*math.pi
    blink = fr in (15,16) or squint>0.5 or yawn>0.45 or sleep
    breath = 1 if math.sin(ph)>0.3 else 0
    tip = math.sin(ph*2)*1.2 if not sleep else math.sin(ph)*0.8
    eartw = fr in (5,6)
    L=[[None]*W for _ in range(H)]
    def put(part,f,sf,z):
        for y in range(H):
            for x in range(W):
                if f(x+.5,y+.5)<0:
                    c=L[y][x]
                    if c is None or z>=c[2]: L[y][x]=(part,sf(x+.5,y+.5),z)
    hb=breath  # head moves with breath
    if sleep: hb=13-breath  # head down on the tail, lifted by each breath
    # ears (behind head)
    for ex,side in ((17,-1),(47,1)):
        ey=20+hb-(1 if (eartw and side>0) else 0)
        put('ear',ell(ex,ey,4.6,3.8),lambda x,y,ex=ex:'d' if (x-ex)*1>1 else 'm',1)
        put('ear',ell(ex,ey+0.6,2.4,2.0),lambda x,y:'dd',1.1)
    # body
    if sleep: put('body',ell(38,47-breath*0.5,21,13.5+breath*0.5),shade(38,46,21,13.5),2)
    else: put('body',ell(32,48-breath*0.5,18,13+breath*0.5),shade(32,47,18,13),2)
    # chest
    if not sleep: put('chest',ell(32,47,8,8),lambda x,y:'hl' if x<33 else 'l',2.2)
    # paws
    for px_ in (25,39):
        put('paw',ell(px_,57,4.5,3),lambda x,y:'hl' if y<57 else 'l',2.5)
    # head
    hcx,hcy=32,29+hb
    put('head',ell(hcx,hcy,18,12.5),shade(hcx,hcy,18,12.5),4)
    # cheek fluff (wide sideburns)
    put('head',ell(15,34+hb,6.5,4.2),lambda x,y:'l' if x<14 and y<34+hb else 'm',4)
    put('head',ell(49,34+hb,6.5,4.2),lambda x,y:'m' if y<33+hb else 'd',4)
    put('head',tri((10,35+hb),(8,39+hb),(14,37+hb)),lambda x,y:'m',4)
    put('head',tri((54,35+hb),(56,39+hb),(50,37+hb)),lambda x,y:'d',4)
    # muzzle + chin
    put('muzzle',ell(32,35+hb,7.5,4.6),lambda x,y:'w' if y<35+hb else 'hl',5)
    put('muzzle',ell(32,39.5+hb,4.5,2.2),lambda x,y:'w',5)
    if hat: # red hat, its end hanging to the right; to the left in sleep, clear of the Zs
        m=-1 if sleep else 1
        for i in range(40):
            t=i/39
            x=32+m*(-1*(1-t)**2+2*2*t*(1-t)+14*t*t+0.7*math.sin(ph)*t*t); y=15*(1-t)**2+2*3*t*(1-t)+10.5*t*t+hb
            r=8.2-6.2*t
            put('hat',lambda xx,yy,e=ell(x,y,r,r):e(xx,yy) if yy<18.6+hb else 1,lambda xx,yy,x=x,y=y,r=r:'rl' if (xx-x)+(yy-y)<-r*0.75 else 'rd' if (xx-x)*0.6+(yy-y)>r*0.75 else 'r',5.5+t*0.01)
        put('pom',ell(x+m*0.6,y+1.2,2.7,2.7),lambda xx,yy:'w' if yy<y+1.8 else 'hl',6.2)
        put('trim',ell(32,18.6+hb,12.6,2.7),lambda xx,yy:'w' if yy<19.2+hb else 'hl',6.2)
    # scarf (Wynland blue), knot + flowing end
    def sc(cy):
        def f(x,y):
            ny=(y-cy)
            return 'sh' if ny<-1.6 else 'sl' if ny<-0.4 else 'sm' if ny<1.2 else 'sd'
        return f
    e1=ell(32,38.5+hb,15.8,7.2); e2=ell(32,35.2+hb,15.0,6.4)
    def band(x,y): return -1 if (e1(x,y)<0 and e2(x,y)>0) else 1
    def bsh(x,y):
        v=e2(x,y)
        return 'sh' if v<0.12 and x<30 else 'sl' if v<0.3 else 'sm' if v<0.55 or x<36 else 'sd'
    put('scarf',band,bsh,4.8)
    N=40
    for i in range(N):
        t=i/(N-1)
        x=42+t*(13+wind*5)
        y=45.5+hb+t*2.0-wind*4.5*t+math.sin(t*4.5-ph*2*(1+wind*2))*1.5*t*(1+wind*1.3)
        r=2.8-1.0*t
        if sleep: x,y,r=43+t*5+0.6*math.sin(ph)*t,41+hb+t*4.5,2.6-0.5*t # hangs over the tail
        def fs(xx,yy,y0=y,r=r):
            ny=(yy-y0)/r
            return 'sl' if ny<-0.35 else 'sm' if ny<0.4 else 'sd'
        put('scarf',ell(x,y,r,r),fs,(7 if sleep else 4.9)+t*0.01)
    ky=44.8+hb-(4 if sleep else 0)
    put('scarf',ell(42,ky,2.8,2.6),lambda x,y:'sm' if y>ky-0.8 else 'sl',7.05 if sleep else 4.95)
    # tail in front, curled along the bottom
    pts=[]
    N=90
    for i in range(N):
        t=i/(N-1)
        x=51-t*31 if not sleep else 57-t*44
        y=56+math.sin(t*math.pi)*2.5 - (tip if t>0.8 else 0)*(t-0.8)*6
        r=4.4-0.8*t
        pts.append((x,y,r,t))
    for (x0,y0,r,t) in pts:
        def s(x,y,x0=x0,y0=y0,r=r,t=t):
            if t>0.9: return 'dd' if (y-y0)/r<-0.3 else 'pup'
            band=(int((t*34)/5.2))%2==1
            ny=(y-y0)/r
            base='hl' if ny<-0.4 else 'l' if ny<0.25 else 'm'
            if band: base={'hl':'d','l':'d','m':'dd'}[base]
            return base
        put('tail',ell(x0,y0,r,r),s,6+t*0.1)
    img=[[L[y][x][1] if L[y][x] else None for x in range(W)] for y in range(H)]
    def px(x,y,c):
        if 0<=x<W and 0<=y<H and img[y][x] is not None: img[y][x]=c
    # separation lines between overlapping parts
    for y in range(H):
        for x in range(W):
            c=L[y][x]
            if not c: continue
            for dx,dy in((1,0),(0,1),(-1,0),(0,-1)):
                if 0<=x+dx<W and 0<=y+dy<H:
                    n=L[y+dy][x+dx]
                    if n and n[0]!=c[0] and n[2]>c[2]+0.5 and c[0] not in('chest',) and not (c[0]=='head' and n[0]=='muzzle') and not(c[0]=='body' and n[0]=='paw') and not(c[0]=='scarf' and n[0]=='scarf'):
                        img[y][x]='dd' if c[1] in ('d','m') else 'd'
    # forehead spots
    for (sx,sy) in ((26,20),(30,19),(34,19),(38,20),(28,22),(32,21),(36,22),(24,23),(40,23),(31,24),(33,24)):
        if L[sy+hb][sx] and L[sy+hb][sx][0] in ('hat','trim'): continue
        px(sx,sy+hb,'d' if (sx+sy)%2 else 'dd')
    # cheek stripes
    for (a,b) in (((18,31),(14,33)),((19,33),(14,36)),((46,31),(50,33)),((45,33),(50,36))):
        n=6
        for i in range(n+1):
            xx=round(a[0]+(b[0]-a[0])*i/n); yy=round(a[1]+(b[1]-a[1])*i/n)
            px(xx,yy+hb,'dd')
    # eyes
    ey=28+hb
    for ex,side in ((24.5,-1),(39.5,1)):
        cx=int(ex)
        # white rim below
        for xx in range(cx-3,cx+4):
            if abs(xx-ex)<3.2: px(xx,ey+3,'w')
        if blink:
            for xx in range(cx-3,cx+4): px(xx,ey+1,'pup')
            if sleep: # lids curve down, outer corners up
                for xx in (cx-3,cx+3): px(xx,ey+1,'hl'); px(xx,ey,'pup')
        else:
            for yy in range(ey-3,ey+3):
                for xx in range(cx-3,cx+4):
                    d=((xx+.5-ex)/3.3)**2+((yy+.5-ey)/3.0)**2
                    if d<1: px(xx,yy,'eye' if yy>=ey-1 else 'eyed')
            for yy in range(ey-1,ey+2):
                for xx in range(cx-1,cx+1):
                    px(xx,yy,'pup')
            px(cx-2,ey-1,'w'); px(cx+1,ey+1,'hl')
            # heavy grumpy lid: dark line across top + fur over it
            for xx in range(cx-3,cx+4):
                px(xx,ey-3,'dd')
            for xx in range(cx-3,cx+4):
                if (xx-cx)*side<0: px(xx,ey-2,'dd')
        # brow fur
        for xx in range(cx-3,cx+4): 
            if img[ey-4][xx] is not None: px(xx,ey-4,'hl' if side<0 else 'l')
    for (sx,sy,c) in ((41,44,'sh'),(42,44,'sh'),(43,45,'sh'),(42,46,'sl'),(41,45,'sh')):
        px(sx,sy+hb-(4 if sleep else 0),c)
    # nose + mouth (grumpy)
    for (nx,ny,c) in ((31,32,'nose'),(32,32,'nose'),(30,31,'nose'),(33,31,'nose'),(31,31,'nose'),(32,31,'nose'),(31,33,'nosed'),(32,33,'nosed')):
        px(nx,ny+hb,c)
    if yawn>0.15:
        ry=1.2+3.2*yawn; rx=1.4+1.6*yawn
        for yy in range(33,41):
            for xx in range(27,38):
                d=((xx+.5-32)/rx)**2+((yy+.5-(34.2+ry*0.85))/ry)**2
                if d<1: px(xx,yy+hb,'pink' if (yy+.5)>34.2+ry*1.1 else 'nosed')
        if yawn>0.6:
            px(30,35+hb,'w'); px(33,35+hb,'w')
    else:
        for (mx,my) in ((31,34),(32,34),(30,35),(33,35),(29,36),(34,36)):
            px(mx,my+hb,'nosed')
    # outline
    o=[[False]*W for _ in range(H)]
    for y in range(H):
        for x in range(W):
            if img[y][x] is None and any(0<=x+dx<W and 0<=y+dy<H and img[y+dy][x+dx] is not None for dx,dy in((1,0),(0,1),(-1,0),(0,-1))):
                o[y][x]=True
    for y in range(H):
        for x in range(W):
            if o[y][x]: img[y][x]='ol'
    if sleep: # two Zs drift up and to the right, half a loop apart
        for start in (0,12):
            t=((fr-start)%24)/24
            n=3 if t<0.35 else 4 if t<0.7 else 5
            x0=int(47+t*9+1.5*math.sin(t*2*math.pi)); y0=int(24-t*21)
            if t>0.92: continue
            cells=[(i,0) for i in range(n)]+[(i,n-1) for i in range(n)]+[(n-1-i,i) for i in range(n)]
            for (a,b) in cells:
                if 0<=x0+a<W and 0<=y0+b<H and img[y0+b][x0+a] is None: img[y0+b][x0+a]='sh'
    im=Image.new('RGBA',(W,H),(0,0,0,0))
    for y in range(H):
        for x in range(W):
            if img[y][x]: im.putpixel((x,y),P[img[y][x]]+(255,))
    return im
if __name__=='__main__':
    out=sys.argv[1]
    if sys.argv[2:]==['sleep']:
        fr=[render(i,sleep=True) for i in range(24)]
        fr[0].save(out+'/manul-sleep.png',optimize=True)
        fr[0].save(out+'/manul-sleep.gif',save_all=True,append_images=fr[1:],duration=150,loop=0,disposal=2)
        sys.exit()
    if sys.argv[2:]==['newyear']:
        for (name,sl,dur) in (('mascot-ny',False,110),('manul-sleep-ny',True,150)):
            f=[render(i,sleep=sl,hat=True) for i in range(24)]
            f[0].save(out+'/'+name+'.png',optimize=True)
            f[0].save(out+'/'+name+'.gif',save_all=True,append_images=f[1:],duration=dur,loop=0,disposal=2)
        sys.exit()
    fr=[render(i) for i in range(24)]
    fr[0].save(out+'/manul_64.png')
    fr[0].resize((512,512),Image.NEAREST).save(out+'/manul_512.png')
    big=[f.resize((384,384),Image.NEAREST) for f in fr]
    big[0].save(out+'/manul_idle.gif',save_all=True,append_images=big[1:],duration=110,loop=0,disposal=2)
