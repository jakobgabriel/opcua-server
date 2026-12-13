"""Draws docs/architecture.svg. Run: python3 docs/diagrams/architecture.py docs/architecture.svg"""
import sys
W,H=1320,860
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

# process
o.append('<rect x="260" y="20" width="1040" height="660" rx="14" fill="#fbfbfb" stroke="#333" stroke-width="2"/>')
o.append('<text x="282" y="50" font-size="17" font-weight="700" fill="#222">opcua-server — one C process, one JSON config</text>')
band(280,70,1000,200,'OPC UA server · open62541','#4f9150')
box(300,110,300,140,'srv',['Hub namespace','urn:opcua-server:hub','tags · bridge nodes','UNS/ · machine folders'])
box(620,110,230,140,'srv',['Demo and models','simulators · NodeSet2','methods · events','history'])
box(870,110,180,140,'srv',['PubSub','UDP · MQTT','Ethernet'])
box(1070,110,190,140,'srv',['Security','policies · users','x509 · trust list'])
band(280,300,1000,360,'Gateway · in the same process, no client session','#c98a2b')
box(300,440,200,80,'gw',['HTTP API :8080','REST · SSE · WebSocket'])
box(540,345,320,100,'gw',['Gateway loop','one thread owns all state','tags · routes · bridges · state file'])
o.append('<text x="890" y="372" font-size="12.5" fill="#5c3d0c">Every connector runs its I/O on its own</text>')
o.append('<text x="890" y="390" font-size="12.5" fill="#5c3d0c">thread: reconnect backoff, offline queue,</text>')
o.append('<text x="890" y="408" font-size="12.5" fill="#5c3d0c">counters. Routes and bridges have their</text>')
o.append('<text x="890" y="426" font-size="12.5" fill="#5c3d0c">own bounded queues.</text>')
box(540,540,220,100,'gw',['IT connectors','opcua · mqtt · sparkplug','websocket · rest'])
box(780,540,220,100,'fleet',['Edge fleet','registry · signed configs','deploy on click'])
box(1020,540,240,100,'gw',['PLC connectors','modbus · s7 · s7plus · ads'])
# clients
box(20,150,200,80,'cli',['OPC UA clients','UaExpert · SCADA · MES'])
box(20,440,200,80,'cli',['API clients','apps · dashboards · Studio'])
# externals
box(300,740,160,90,'ext',['OPC UA servers','other servers'])
box(480,740,160,90,'ext',['WebSocket','HTTP APIs · MES'])
box(660,740,220,90,'ext',['MQTT broker','UNS · Sparkplug B','edges of the fleet'])
box(900,740,160,90,'ext',['Kubernetes API','edge containers'])
box(1080,740,180,90,'ext',['PLCs','Modbus · S7 · TwinCAT'])
# arrows
path('M220,190 H296',both=False); label(258,178,'opc.tcp')
path('M220,480 H296'); label(258,468,'HTTP')
path('M500,470 H520 V420 H536')
path('M570,349 V290 H450 V254',both=True); label(588,292,'values in · client writes and method calls out','start')
path('M650,445 V536',both=True)
path('M800,445 V536',both=True)
path('M845,445 V480 H1140 V536',both=True)
path('M560,640 V690 H380 V736'); path('M600,640 V736'); path('M700,640 V736')
path('M840,640 V736',color='#c0563f'); label(846,700,'signed configs','start','#c0563f')
path('M960,640 V736',color='#c0563f'); label(966,700,'Deployments','start','#c0563f')
path('M1150,640 V736')
svg=f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}" font-family="Inter, 'Segoe UI', Helvetica, Arial, sans-serif">
<defs><marker id="e" viewBox="0 0 10 10" refX="9" refY="5" markerWidth="7" markerHeight="7" orient="auto"><path d="M0,0 L10,5 L0,10 z" fill="context-stroke"/></marker>
<marker id="s" viewBox="0 0 10 10" refX="1" refY="5" markerWidth="7" markerHeight="7" orient="auto"><path d="M10,0 L0,5 L10,10 z" fill="context-stroke"/></marker></defs>
<rect width="{W}" height="{H}" fill="#fff"/>
''' + "\n".join(o) + "\n</svg>\n"
open(sys.argv[1],'w').write(svg)
