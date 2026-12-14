<template>
  <div class="ins">
    <div class="tiles">
      <div v-for="t in tiles" :key="t.l" class="tile" :class="t.c">
        <span>{{ t.l }}</span><b>{{ t.v }}</b><i>{{ t.u }}</i>
      </div>
    </div>
    <div class="grid">
      <div class="panel">
        <h3>Barrel temperature profile <small>main extruder, setpoint {{ f(h['Set/MeltTemp'], 0) }} °C</small></h3>
        <div class="bars">
          <div v-for="z in zones" :key="z.n" class="zone">
            <div class="col"><div class="fill" :style="{ height: z.p + '%' }" :class="{ off: z.d > 6 }"></div></div>
            <b>{{ f(z.v, 0) }}°</b><span>{{ z.n }}</span>
          </div>
        </div>
      </div>
      <div class="panel">
        <h3>OEE since {{ since }} <small>A × P × Q</small></h3>
        <div v-for="x in oee" :key="x.l" class="meter">
          <span>{{ x.l }}</span><div class="track"><div :style="{ width: (x.v * 100).toFixed(1) + '%' }" :class="x.v > .85 ? 'g' : x.v > .6 ? 'y' : 'r'"></div></div><b>{{ (x.v * 100).toFixed(1) }} %</b>
        </div>
      </div>
    </div>
    <div class="panel">
      <h3>Machines and their PLCs <small>values from the UNS, quality from opcua-server's connectors</small></h3>
      <table>
        <tr><th>Machine</th><th>PLC</th><th>Protocol</th><th>Connection</th><th>State</th><th>Alarm</th><th>Key value</th></tr>
        <tr v-for="(o, n) in m" :key="n" :class="{ bad: !o._good, flt: o.AlarmCode }">
          <td>{{ o._title }}</td><td>{{ o._vendor }}</td><td>{{ o._kind }}</td>
          <td>{{ o._good ? 'good' : 'LOST' }}</td>
          <td>{{ state(o) }}</td><td>{{ o.AlarmCode || '' }}</td><td>{{ key(n, o) }}</td>
        </tr>
      </table>
    </div>
  </div>
</template>

<script>
export default {
  data () { return { last: null } },
  watch: { msg: { immediate: true, handler (m) { if (m && m.payload && m.payload.head) this.last = m.payload } } },
  computed: {
    s () { return this.last || { head: {}, m: {}, kpi: {} } },
    h () { return this.s.head || {} },
    m () { return this.s.m || {} },
    k () { return this.s.kpi || {} },
    since () { return this.k.since ? new Date(this.k.since).toLocaleTimeString() : '—' },
    tiles () {
      const h = this.h, k = this.k, st = ['Stopped', 'Starting', 'Running', 'Stopping', 'Fault'][h['State/Code']] || '—'
      const left = (h['Order/Quantity'] || 0) - (h['Order/Done'] || 0), spd = h['Act/LineSpeed'] || 0
      const cut = (h['Set/CutLength'] || 6000) / 1000
      return [
        h._good === false
          ? { l: 'Line state', v: 'head PLC offline', u: 'last known: ' + st, c: 'r' }
          : { l: 'Line state', v: this.s.ok ? st : 'no data', u: h['Alarm/Code'] ? 'alarm ' + h['Alarm/Code'] : '', c: ['', 'y', 'g', 'y', 'r'][h['State/Code']] },
        { l: 'Line speed', v: this.f(spd, 2), u: 'm/min of ' + this.f(h['Set/LineSpeed'], 1) },
        { l: 'Output', v: this.f(h['Act/Output'], 1), u: 'kg/h' },
        { l: 'Meter weight', v: this.f(h['Act/MeterWeight'], 0), u: 'g/m' },
        { l: 'Power', v: this.f(h['Act/Power'], 1), u: 'kW' },
        { l: 'Specific energy', v: this.f(k.specificEnergy, 3), u: 'kWh/kg' },
        { l: 'OEE', v: this.pct(k.oee), u: '%', c: k.oee > 0.85 ? 'g' : k.oee > 0.6 ? 'y' : 'r' },
        { l: 'Good pieces', v: h['Count/Good'] ?? '—', u: 'pcs' },
        { l: 'Scrap rate', v: this.pct(k.scrapRate), u: '% (' + (h['Count/Scrap'] ?? 0) + ' pcs)', c: k.scrapRate > 0.02 ? 'r' : '' },
        { l: 'Order ' + (h['Order/Number'] ?? ''), v: (h['Order/Done'] ?? 0) + ' / ' + (h['Order/Quantity'] ?? 0), u: spd > 0.1 && left > 0 ? '~' + Math.ceil(left * cut / spd) + ' min left' : 'pcs' },
        { l: 'Bundles', v: (this.m.Packaging || {})['Count/Bundles'] ?? '—', u: 'packed' },
        { l: 'Saw blade', v: this.f((this.m.Cutter || {})['Act/BladeWear'], 0), u: '% worn', c: (this.m.Cutter || {})['Act/BladeWear'] > 80 ? 'r' : '' }
      ]
    },
    zones () {
      const e = this.m.Extruder1 || {}, sp = this.h['Set/MeltTemp'] || 200
      const zsp = [sp - 25, sp - 15, sp - 5, sp, sp]
      return ['Zone1', 'Zone2', 'Zone3', 'Zone4', 'Melt'].map((n, i) => {
        const v = e[i < 4 ? 'Barrel/' + n : 'Act/MeltTemp'] || 0
        return { n, v, p: Math.max(2, Math.min(100, v / (sp + 40) * 100)), d: Math.abs(v - zsp[i]) }
      })
    },
    oee () { const k = this.k; return [{ l: 'Availability', v: k.availability || 0 }, { l: 'Performance', v: k.performance || 0 }, { l: 'Quality', v: k.quality ?? 1 }, { l: 'OEE', v: k.oee || 0 }] }
  },
  methods: {
    f (v, d = 1) { return typeof v === 'number' ? v.toFixed(d) : v ?? '—' },
    pct (v) { return typeof v === 'number' ? (v * 100).toFixed(1) : '—' },
    state (o) {
      if (o.State !== undefined && o.State !== null) return ['off', 'starting', 'running', 'fault'][o.State] || o.State
      return o.Running ? 'running' : o['Cmd/Run'] ? 'starting' : 'off'
    },
    key (n, o) {
      const k = { Extruder1: ['Act/Throughput', 'kg/h'], Extruder2: ['Act/Throughput', 'g/h'], VacuumTank: ['Act/Vacuum', 'mbar'], CoolingBath: ['Act/WaterTemp', '°C'], Puller: ['Act/Speed', 'm/min'], Lamination: ['Act/FoilLeft', 'm foil'], Cutter: ['Count/Cuts', 'cuts'], Packaging: ['Count/Bundles', 'bundles'] }[n]
      return k ? this.f(o[k[0]], typeof o[k[0]] === 'number' && Number.isInteger(o[k[0]]) ? 0 : 1) + ' ' + k[1] : ''
    }
  }
}
</script>

<style>
.ins { font-family: system-ui, sans-serif; }
.ins .tiles { display: grid; grid-template-columns: repeat(auto-fill, minmax(9.5rem, 1fr)); gap: 8px; }
.ins .tile { background: #fff; border: 1px solid #d9d9e0; border-left: 6px solid #8b949e; border-radius: 6px; padding: 8px; display: flex; flex-direction: column; }
.ins .tile.g { border-left-color: #2ea043; } .ins .tile.y { border-left-color: #d29922; } .ins .tile.r { border-left-color: #f85149; }
.ins .tile span { font-size: .72rem; color: #57606a; } .ins .tile b { font-size: 1.35rem; } .ins .tile i { font-size: .72rem; color: #57606a; font-style: normal; }
.ins .grid { display: grid; grid-template-columns: repeat(auto-fit, minmax(18rem, 1fr)); gap: 8px; margin-top: 8px; }
.ins .panel { background: #fff; border: 1px solid #d9d9e0; border-radius: 6px; padding: 10px; margin-top: 8px; overflow-x: auto; }
.ins .grid .panel { margin-top: 0; }
.ins h3 { margin: 0 0 8px; font-size: .95rem; } .ins h3 small { color: #57606a; font-weight: 400; }
.ins .bars { display: flex; gap: 14px; align-items: flex-end; height: 9rem; }
.ins .zone { display: flex; flex-direction: column; align-items: center; font-size: .75rem; }
.ins .zone .col { width: 2.2rem; height: 6.5rem; background: #eaeef2; border-radius: 4px; display: flex; align-items: flex-end; }
.ins .zone .fill { width: 100%; background: linear-gradient(#f85149, #d29922); border-radius: 4px; } .ins .zone .fill.off { background: #8b949e; }
.ins .meter { display: grid; grid-template-columns: 6.5rem 1fr 4.5rem; gap: 8px; align-items: center; font-size: .8rem; margin: 6px 0; }
.ins .track { background: #eaeef2; height: .8rem; border-radius: 4px; overflow: hidden; } .ins .track div { height: 100%; }
.ins .track .g { background: #2ea043; } .ins .track .y { background: #d29922; } .ins .track .r { background: #f85149; }
.ins table { border-collapse: collapse; width: 100%; font-size: .8rem; } .ins th, .ins td { text-align: left; padding: 4px 6px; border-bottom: 1px solid #eaeef2; white-space: nowrap; }
.ins tr.bad td { background: #f3e8ff; } .ins tr.flt td { background: #ffebe9; }
</style>
