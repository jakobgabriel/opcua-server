"""Draws docs/architecture.svg. Run: python3 docs/diagrams/architecture.py docs/architecture.svg"""
import sys
W,H=1320,900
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


CX=[175,405,635,865,1095]; CW=200
def cx(i): return CX[i]+CW/2
def layer(y,h,title,sub,fill):
    o.append(f'<rect x="10" y="{y}" width="1300" height="{h}" rx="10" fill="{fill}"/>')
    o.append(f'<text x="24" y="{y+h/2-4}" font-size="15" font-weight="700" fill="#333">{title}</text>')
    for j,line in enumerate(sub if isinstance(sub,list) else [sub]):
        o.append(f'<text x="24" y="{y+h/2+15+j*16}" font-size="12" fill="#666">{line}</text>')
layer(10,130,'North','who uses the data','#f4f8fd')
layer(155,310,'This server','opcua-server','#fbf7f0')
layer(480,115,'Transport','broker or OPC UA','#f6f4fb')
layer(610,155,'Edge',['one container per PLC','Kubernetes · Compose'],'#fdf5f2')
layer(780,110,'Field','PLCs, machines','#f3f6f3')

# north consumers
for i,l in enumerate([['OPC UA clients','SCADA · MES · historians'],['MQTT / UNS','consumers'],['Sparkplug B','host applications'],['Apps · dashboards','Studio · scripts'],['HTTP APIs · MES','WebSocket peers']]):
    box(CX[i],30,CW,90,'cli',l)
# central
o.append('<rect x="165" y="165" width="1140" height="290" rx="12" fill="none" stroke="#333" stroke-width="2"/>')
for i,(k,l) in enumerate([('srv',['OPC UA endpoint','opc.tcp :4840']),('gw',['opcua-to-mqtt','bridge']),('gw',['opcua-to-sparkplug','bridge']),('gw',['HTTP API :8080','REST · SSE · WebSocket']),('gw',['opcua-to-websocket','rest push'])]):
    box(CX[i],180,CW,66,k,l)
box(175,270,1120,80,'srv',['OPC UA address space and gateway','UNS/Acme/Plant1/Line1/Cell1/… · machine folders: EdgeId · Kind · Online · Deployment','tags · routes · bridges · methods · events · history'])
box(175,374,200,66,'gw',['sparkplug-to-opcua','places edges by {uns}'])
box(405,374,430,66,'gw',['mqtt-to-opcua · routes','any topic into tags'])
box(865,374,200,66,'fleet',['Edge fleet','registry · signed configs'])
box(1095,374,200,66,'gw',['opcua connector','routes · bridges'])
# transport
box(175,500,660,80,'ext',['MQTT broker','Sparkplug B spBv1.0/… · UNS topics','edge configs and status: uns/$edge/&lt;id&gt;/…'])
box(1095,500,200,80,'ext',['OPC UA server','of a machine or line'])
# edge layer
# edge and field: one column per PLC kind (six columns, narrower than the five above)
EX=[175,365,555,745,935,1125]; EW=170
def ex(i): return EX[i]+EW/2
o.append('<rect x="165" y="620" width="950" height="135" rx="10" fill="none" stroke="#c0563f" stroke-width="1.5" stroke-dasharray="6 4"/>')
for i,(eid,k) in enumerate([('cell1-ads','ads connector'),('cell2-mb','modbus connector'),('cell3-s7','s7 · s7plus connector'),('cell4-omron','fins connector'),('cell5-logix','cip connector')]):
    box(EX[i],652,EW,90,'gw',[f'edge {eid}',k,'Sparkplug B edge node'])
# field
for i,l in enumerate([['TwinCAT','Beckhoff · ADS'],['Modbus TCP / RTU','devices · PLCs'],['Siemens S7','300/400 · 1200/1500'],['Omron','CS · CJ · CP · NJ/NX'],['Allen-Bradley','Logix · Micro800']]):
    box(EX[i],795,EW,80,'ext',l)
box(EX[5],795,EW,80,'ext',['Machine','with its own OPC UA'])
# arrows north
for i in range(5): path(f'M{cx(i)},176 V124',both=(i in (0,3)))
for i in range(5): path(f'M{cx(i)},266 V250',both=True)
for x in (275,620,1195): path(f'M{x},354 V370',both=True)
path('M965,354 V370',both=True)
path('M275,496 V444',both=True); label(281,474,'births · data · DCMD','start')
path('M620,496 V444',both=True)
path('M1195,496 V444',both=True); label(1189,474,'subscribe · write · call','end')
path('M900,440 V466 H800 V496',color='#c0563f'); label(850,458,'configs','middle','#c0563f')
path('M1040,440 V616',color='#c0563f',dash=True); label(1046,520,'deploy on click','start','#c0563f')
for i in range(3): path(f'M{ex(i)},648 V584',both=True)
path(f'M{ex(3)},648 V608 H780 V584',both=True)
path(f'M{ex(4)},648 V596 H810 V584',both=True)
label(ex(0)+6,606,'Sparkplug B up · configs down','start')
for i,p in enumerate(['ADS','Modbus','S7','FINS','EtherNet/IP']): path(f'M{ex(i)},791 V746',both=True); label(ex(i)+6,772,p,'start')
path(f'M{ex(5)},791 V584',both=True); label(ex(5)+6,700,'OPC UA','start')
svg=f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}" font-family="Inter, 'Segoe UI', Helvetica, Arial, sans-serif">
<defs><marker id="e" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto"><path d="M0,0 L10,5 L0,10 z" fill="context-stroke"/></marker>
<marker id="s" viewBox="0 0 10 10" refX="1" refY="5" markerWidth="7" markerHeight="7" orient="auto"><path d="M10,0 L0,5 L10,10 z" fill="context-stroke"/></marker></defs>
<rect width="{W}" height="{H}" fill="#fff"/>
''' + "\n".join(o) + "\n</svg>\n"
open(sys.argv[1],'w').write(svg)
