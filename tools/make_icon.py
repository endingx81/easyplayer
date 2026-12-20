# EasyPlayer app icon generator (development only, not shipped).
# Dark rounded square + white play triangle + subtitle bars (teal/white).
# Run from project root: python tools/make_icon.py  -> easyplayer.ico (16/32/48/256)
from PIL import Image, ImageDraw
import io, struct

S = 1024
img = Image.new("RGBA", (S, S), (0,0,0,0))
d = ImageDraw.Draw(img)
# dark rounded square with subtle vertical gradient
top = (23, 38, 53)     # #172635
bot = (13, 24, 36)     # #0d1824
grad = Image.new("RGB", (1, S))
for y in range(S):
    t = y / (S-1)
    grad.putpixel((0,y), tuple(int(top[i]+(bot[i]-top[i])*t) for i in range(3)))
grad = grad.resize((S,S))
mask = Image.new("L", (S,S), 0)
md = ImageDraw.Draw(mask)
md.rounded_rectangle([8,8,S-8,S-8], radius=200, fill=255)
img.paste(grad, (0,0), mask)
d = ImageDraw.Draw(img)
# thin teal outline inset
d.rounded_rectangle([8,8,S-8,S-8], radius=200, outline=(45,212,191,255), width=14)
# play triangle (slightly right of center, upper area)
d.polygon([(350,180),(350,650),(770,415)], fill=(255,255,255,255))
# subtitle bars
d.rounded_rectangle([220,715,804,775], radius=31, fill=(45,212,191,255))
d.rounded_rectangle([320,815,704,868], radius=28, fill=(232,238,244,255))

img.save("easyplayer-256.png")
sizes = [16,32,48,256]
pngs = {}
for s in sizes:
    im = img.resize((s,s), Image.LANCZOS)
    buf = io.BytesIO(); im.save(buf, "PNG"); pngs[s]=buf.getvalue()
    im.save(f"icon-{s}.png")
# build ICO with PNG entries
out = io.BytesIO()
out.write(struct.pack("<HHH", 0, 1, len(sizes)))
offset = 6 + 16*len(sizes)
for s in sizes:
    data = pngs[s]
    out.write(struct.pack("<BBBBHHII", s%256, s%256, 0, 0, 1, 32, len(data), offset))
    offset += len(data)
for s in sizes:
    out.write(pngs[s])
open("easyplayer.ico","wb").write(out.getvalue())
print("ico bytes", len(out.getvalue()))
