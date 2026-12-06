from PIL import Image
import base64, io, sys
ico = Image.open('res/wechatnotify.ico'); ico.size=(256,256)
img = ico.convert('RGBA').resize((192,192), Image.LANCZOS)
buf = io.BytesIO(); img.save(buf, format='PNG', optimize=True)
uri = 'data:image/png;base64,' + base64.b64encode(buf.getvalue()).decode()
for p in sys.argv[1:]:
    s=open(p,encoding='utf-8').read()
    if '__ICON__' not in s:
        print('skip', p); continue
    n=s.count('__ICON__')
    open(p,'w',encoding='utf-8').write(s.replace('__ICON__', uri))
    print('inlined', n, 'into', p)
