"""Draws docs/edge-fleet.svg. Run: python3 docs/diagrams/edge-fleet.py docs/edge-fleet.svg"""
import sys
W,H=1330,670
C={'cli':('#e8f1fb','#4a7fb5','#1d3d5c'),'srv':('#eaf6ea','#4f9150','#1f4720'),
   'gw':('#fff3e0','#c98a2b','#5c3d0c'),'ext':('#f1eefa','#7b67b0','#352a57'),'fleet':('#fde8e4','#c0563f','#5a1e12')}
o=[]
def box(x,y,w,h,kind,lines,bold=True):
    f,s,t=C[kind]
    o.append(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="8" fill="{f}" stroke="{s}" stroke-width="1.5"/>')
    n=len(lines); lh=19; y0=y+h/2-(n-1)*lh/2+5
    for i,l in enumerate(lines):
        wt='600' if (i==0 and bold) else '400'; sz=15 if i==0 else 13
        o.append(f'<text x="{x+w/2}" y="{y0+i*lh}" text-anchor="middle" font-size="{sz}" font-weight="{wt}" fill="{t}">{l}</text>')
def band(x,y,w,h,label,stroke):
    o.append(f'<rect x="{x}" y="{y}" width="{w}" height="{h}" rx="10" fill="none" stroke="{stroke}" stroke-width="1.5" stroke-dasharray="6 4"/>')
    o.append(f'<text x="{x+16}" y="{y+24}" font-size="14" font-weight="600" fill="{stroke}">{label}</text>')
def path(d,color='#555',both=False,dash=False):
    extra=' stroke-dasharray="5 4"' if dash else ''
    ms=' marker-start="url(#s)"' if both else ''
    o.append(f'<path d="{d}" fill="none" stroke="{color}" stroke-width="1.6"{extra} marker-end="url(#e)"{ms}/>')
def label(x,y,t,anchor='middle',color='#444'):
    o.append(f'<text x="{x}" y="{y}" text-anchor="{anchor}" font-size="12.5" fill="{color}" style="paint-order:stroke" stroke="#fff" stroke-width="4">{t}</text>')


o.append('<rect x="200" y="30" width="400" height="560" rx="14" fill="#fbfbfb" stroke="#333" stroke-width="2"/>')
o.append('<text x="220" y="58" font-size="16" font-weight="700" fill="#222">central opcua-server</text>')
box(220,80,360,64,'gw',['REST API /api/v1/edges','register · move · deploy · status'])
box(220,170,360,84,'fleet',['Fleet registry','edges · points · UNS paths','signs each edge config (Ed25519)'])
box(220,280,360,84,'gw',['sparkplug-to-opcua bridge','name template {root}/{uns}/{metric}','only a moved edge is relocated'])
box(220,390,360,84,'srv',['UNS/ in OPC UA','UNS/Acme/Plant1/Line1/Cell1/Counter','machine folder: id · PLC · version · online'])
box(220,500,360,70,'fleet',['Deploy controller','hub.fleet.kubernetes'])
box(20,80,150,64,'cli',['Operators','Studio · scripts'])
box(20,400,150,64,'cli',['OPC UA clients','SCADA · MES'])
box(670,100,220,380,'ext',['MQTT broker','','uns/$edge/&lt;id&gt;/config','retained · signed','','uns/$edge/&lt;id&gt;/status','retained · last will','','spBv1.0/&lt;group&gt;/…','births · data · DCMD'])
for i,(eid,plc,proto) in enumerate([('cell1-ads',['TwinCAT','Beckhoff'],'ADS'),('cell2-mb',['Modbus','PLC'],'Modbus'),('cell3-s7',['S7-1500','Siemens'],'S7')]):
    y=100+i*150
    box(970,y,190,80,'gw',[f'edge {eid}','opcua-server · hub.edge','keeps its config on a volume'])
    box(1220,y+5,90,70,'ext',plc)
    path(f'M890,{y+40} H966',both=True)
    path(f'M1160,{y+40} H1216',both=True); label(1188,y+32,proto)
path('M170,112 H216'); label(193,104,'HTTP')
path('M170,432 H216'); label(193,424,'opc.tcp')
path('M580,212 H666',color='#c0563f'); label(623,204,'configs','middle','#c0563f')
path('M580,322 H666',both=True); label(623,314,'Sparkplug B')
path('M400,364 V386')
path('M580,535 H930 V615 H966',color='#c0563f',dash=True); label(760,527,'deploy on click','middle','#c0563f')
box(970,580,340,70,'ext',['Kubernetes','per edge: Deployment · ConfigMap · PVC'])
path('M1140,580 V514',color='#c0563f',dash=True); label(1146,550,'runs the edges','start','#c0563f')
svg=f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}" font-family="Inter, 'Segoe UI', Helvetica, Arial, sans-serif">
<defs><marker id="e" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto"><path d="M0,0 L10,5 L0,10 z" fill="context-stroke"/></marker>
<marker id="s" viewBox="0 0 10 10" refX="1" refY="5" markerWidth="7" markerHeight="7" orient="auto"><path d="M10,0 L0,5 L10,10 z" fill="context-stroke"/></marker></defs>
<rect width="{W}" height="{H}" fill="#fff"/>
''' + "\n".join(o) + "\n</svg>\n"
open(sys.argv[1],'w').write(svg)
