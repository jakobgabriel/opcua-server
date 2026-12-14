<template>
  <div class="ls">
    <div class="bar" :class="headOk ? 'st' + st : 'st4'">
      <div class="badge">{{ stateName }}</div>
      <div class="txt">
        <div class="big">{{ headOk ? (h['State/Text'] || '—') : 'Head PLC not reachable: the line runs without its controller, values shown are the last known' }}</div>
        <div class="small">Head PLC {{ head._vendor }} · {{ uns }}</div>
      </div>
      <div class="kv"><span>Line speed</span><b>{{ f(h['Act/LineSpeed'], 2) }}</b><i>/ {{ f(h['Set/LineSpeed'], 1) }} m/min</i></div>
      <div class="kv"><span>Output</span><b>{{ f(h['Act/Output'], 1) }}</b><i>kg/h</i></div>
      <div class="kv"><span>Order {{ h['Order/Number'] }}</span><b>{{ h['Order/Done'] || 0 }}</b><i>/ {{ h['Order/Quantity'] }} pcs</i></div>
      <div class="kv"><span>Link</span><b :class="snap.ok ? 'ok' : 'bad'">{{ snap.ok ? 'UNS ●' : 'OFFLINE' }}</b><i>hb {{ h.Heartbeat }}</i></div>
    </div>

    <div v-if="snap.ok && !headOk" class="alarm">⚠ No connection to the head PLC ({{ head._vendor }}): {{ (head._bad || [])[0] }}</div>
    <div v-if="h['Alarm/Code'] && headOk" class="alarm">⚠ Alarm {{ h['Alarm/Code'] }}: {{ h['Alarm/Text'] }}</div>

    <div class="layers">
      <div class="layer"><b>Leitstand</b> (this page) <span>→ OPC UA write → UNS <code>{{ uns }}/Head/Cmd/…</code></span></div>
      <div class="layer"><b>Head PLC</b> {{ head._vendor }} <span>← ADS ← opcua-server · runs the line → OPC UA → UNS <code>…/&lt;Machine&gt;/Cmd/…</code></span></div>
      <div class="layer"><b>Machine PLCs</b> <span>← S7 · S7CommPlus · FINS · Modbus TCP · EtherNet/IP ← opcua-server</span></div>
    </div>

    <div class="line">
      <template v-for="(g, gi) in groups" :key="gi">
        <div class="col">
          <div v-for="n in g" :key="n" class="card" :class="cstate(n)">
            <div class="t">{{ (m[n] || {})._title || n }}</div>
            <div class="v">{{ (m[n] || {})._vendor }} · <b>{{ (m[n] || {})._kind }}</b></div>
            <div class="s">{{ cstate(n) === 'nocomm' ? 'NO PLC CONNECTION' : cstate(n).toUpperCase() }}{{ (m[n] || {}).AlarmCode ? ' · ' + m[n].AlarmCode : '' }}</div>
            <div v-for="r in rows[n]" :key="r[0]" class="r"><span>{{ r[1] }}</span><b>{{ f((m[n] || {})[r[0]], r[2]) }}</b> {{ r[3] }}</div>
          </div>
        </div>
        <div v-if="gi < groups.length - 1" class="arrow">➜</div>
      </template>
    </div>

    <div class="lower">
      <div class="panel">
        <h3>Line control <small>→ head PLC only</small></h3>
        <div class="btns">
          <button class="start" :disabled="!headOk || st !== 0" @click="cmd('Cmd/Start')">▶ Start</button>
          <button class="stop" :disabled="!headOk || !(st === 1 || st === 2)" @click="cmd('Cmd/Stop')">■ Stop</button>
          <button class="reset" :disabled="!headOk || st !== 4" @click="cmd('Cmd/Reset')">↺ Reset</button>
        </div>
        <div class="sps">
          <label v-for="s in setpoints" :key="s.name">
            <span>{{ s.label }}</span>
            <input type="number" :step="s.step" v-model.number="edit[s.name]" :placeholder="f(h[s.name], s.dec)" />
            <em>{{ s.unit }} · now {{ f(h[s.name], s.dec) }}</em>
          </label>
        </div>
        <button class="apply" :disabled="!snap.ok || !Object.keys(dirty).length" @click="apply">Send setpoints to the head PLC</button>
        <div class="reply">{{ reply }}</div>
      </div>
      <div class="panel log">
        <h3>Events and alarms</h3>
        <div v-for="(e, i) in (snap.events || []).slice(0, 14)" :key="i" :class="'ev ' + e.level">
          <span>{{ new Date(e.t).toLocaleTimeString() }}</span> {{ e.text }}
        </div>
      </div>
    </div>
  </div>
</template>

<script>
export default {
  data () {
    return {
      edit: {},
      reply: '',
      last: null,
      groups: [['Extruder1', 'Extruder2'], ['VacuumTank'], ['CoolingBath'], ['Puller'], ['Lamination'], ['Cutter'], ['Packaging']],
      setpoints: [
        { name: 'Set/LineSpeed', label: 'Line speed', unit: 'm/min', step: 0.5, dec: 1 },
        { name: 'Set/MeltTemp', label: 'Melt temperature', unit: '°C', step: 1, dec: 0 },
        { name: 'Set/CutLength', label: 'Cut length', unit: 'mm', step: 10, dec: 0 },
        { name: 'Set/CoexRatio', label: 'Co-extrusion share', unit: '%', step: 0.5, dec: 1 },
        { name: 'Set/PiecesPerBundle', label: 'Pieces per bundle', unit: 'pcs', step: 1, dec: 0 },
        { name: 'Order/Number', label: 'Order number', unit: '', step: 1, dec: 0 },
        { name: 'Order/Quantity', label: 'Order quantity', unit: 'pcs', step: 10, dec: 0 }
      ],
      rows: {
        Extruder1: [['Act/ScrewSpeed', 'Screw', 1, 'rpm'], ['Act/MeltTemp', 'Melt', 1, '°C'], ['Act/MeltPressure', 'Pressure', 0, 'bar'], ['Act/Throughput', 'Output', 1, 'kg/h']],
        Extruder2: [['Act/ScrewSpeed', 'Screw', 1, 'rpm'], ['Act/MeltTemp', 'Melt', 1, '°C'], ['Act/Throughput', 'Output', 0, 'g/h']],
        VacuumTank: [['Act/Vacuum', 'Vacuum', 0, 'mbar'], ['Act/WaterLevel', 'Level', 0, '%']],
        CoolingBath: [['Act/WaterTemp', 'Water', 1, '°C'], ['Act/Flow', 'Flow', 1, 'm³/h'], ['Act/ProfileTemp', 'Profile', 1, '°C']],
        Puller: [['Act/Speed', 'Speed', 2, 'm/min'], ['Act/Force', 'Force', 1, 'kN']],
        Lamination: [['Act/WebSpeed', 'Web', 2, 'm/min'], ['Act/Tension', 'Tension', 0, 'N'], ['Act/FoilLeft', 'Foil', 0, 'm']],
        Cutter: [['Count/Cuts', 'Cuts', 0, ''], ['Act/LastLength', 'Last', 1, 'mm'], ['Act/BladeWear', 'Blade', 0, '%']],
        Packaging: [['Count/Bundles', 'Bundles', 0, ''], ['Count/InBundle', 'In bundle', 0, 'pcs'], ['Count/Rejects', 'Rejects', 0, 'pcs']]
      }
    }
  },
  computed: {
    snap () { return this.last || { head: {}, m: {}, events: [] } },
    h () { return this.snap.head || {} },
    head () { return this.snap.head || {} },
    m () { return this.snap.m || {} },
    uns () { return this.snap.uns || '' },
    st () { return this.h['State/Code'] ?? -1 },
    headOk () { return !!this.snap.ok && this.head._good !== false },
    stateName () { if (this.snap.ok && !this.headOk) return 'NO HEAD PLC'; return this.snap.ok ? (['STOPPED', 'STARTING', 'RUNNING', 'STOPPING', 'FAULT'][this.st] || '?') : 'NO DATA' },
    dirty () { return Object.fromEntries(Object.entries(this.edit).filter(([, v]) => v !== '' && v !== null && v !== undefined)) }
  },
  watch: {
    msg: {
      immediate: true,
      handler (m) {
        if (m && typeof m.payload === 'string') this.reply = m.payload
        else if (m && m.payload && m.payload.head) this.last = m.payload
      }
    }
  },
  methods: {
    f (v, d = 1) { return typeof v === 'number' ? v.toFixed(d) : v === true ? 'on' : v === false ? 'off' : v ?? '—' },
    cstate (n) {
      const o = this.m[n] || {}
      if (!o._good) return 'nocomm'
      if (o.AlarmCode) return 'fault'
      const s = o.State !== undefined ? o.State : (o.Running ? 2 : o['Cmd/Run'] ? 1 : 0)
      return ['off', 'starting', 'running', 'fault'][s] || 'off'
    },
    cmd (name) { this.reply = 'sending ' + name + ' …'; this.send({ topic: 'cmd', payload: { name, value: true } }) },
    apply () {
      const writes = Object.entries(this.dirty).map(([name, value]) => ({ name, value: Number(value) }))
      this.reply = 'sending …'
      this.send({ topic: 'cmd', payload: { writes } })
      this.edit = {}
    }
  }
}
</script>

<style>
.ls { font-family: system-ui, sans-serif; color: #e6edf3; background: #0d1117; padding: 10px; border-radius: 6px; }
.ls .bar { display: flex; flex-wrap: wrap; gap: 14px; align-items: center; padding: 10px; border-radius: 6px; background: #161b22; border-left: 8px solid #6e7681; }
.ls .bar.st2 { border-color: #2ea043; } .ls .bar.st1, .ls .bar.st3 { border-color: #d29922; } .ls .bar.st4 { border-color: #f85149; }
.ls .badge { font-weight: 800; font-size: 1.2rem; letter-spacing: .05em; min-width: 7.5rem; }
.ls .txt { flex: 1 1 16rem; } .ls .big { font-size: 1.05rem; font-weight: 600; } .ls .small { color: #8b949e; font-size: .75rem; }
.ls .kv { display: flex; flex-direction: column; min-width: 7rem; } .ls .kv span { color: #8b949e; font-size: .72rem; }
.ls .kv b { font-size: 1.3rem; } .ls .kv i { color: #8b949e; font-size: .72rem; font-style: normal; }
.ls .ok { color: #3fb950; } .ls .bad { color: #f85149; }
.ls .alarm { margin-top: 8px; padding: 8px 10px; background: #3d1214; border: 1px solid #f85149; border-radius: 6px; font-weight: 600; }
.ls .layers { margin: 8px 0; font-size: .75rem; color: #8b949e; display: grid; gap: 2px; }
.ls .layers b { color: #c9d1d9; } .ls .layers code { color: #79c0ff; }
.ls .line { display: flex; align-items: center; gap: 4px; overflow-x: auto; padding: 6px 0; }
.ls .col { display: flex; flex-direction: column; gap: 6px; }
.ls .arrow { color: #6e7681; font-size: 1.2rem; }
.ls .card { min-width: 9.5rem; padding: 7px; border-radius: 6px; background: #161b22; border-top: 5px solid #6e7681; font-size: .75rem; }
.ls .card.running { border-color: #2ea043; } .ls .card.starting { border-color: #d29922; }
.ls .card.fault { border-color: #f85149; background: #2a1215; } .ls .card.nocomm { border-color: #a371f7; background: #1f1530; }
.ls .card .t { font-weight: 700; font-size: .85rem; } .ls .card .v { color: #8b949e; font-size: .65rem; min-height: 1.6em; }
.ls .card .s { font-weight: 700; margin: 3px 0; } .ls .card .r { display: flex; gap: 4px; } .ls .card .r span { color: #8b949e; flex: 1; }
.ls .lower { display: grid; grid-template-columns: minmax(18rem, 1fr) minmax(18rem, 1fr); gap: 10px; margin-top: 6px; }
@media (max-width: 800px) { .ls .lower { grid-template-columns: 1fr; } }
.ls .panel { background: #161b22; border-radius: 6px; padding: 10px; } .ls h3 { margin: 0 0 8px; font-size: .95rem; } .ls h3 small { color: #8b949e; font-weight: 400; }
.ls .btns { display: flex; gap: 8px; margin-bottom: 10px; }
.ls button { border: 0; border-radius: 6px; padding: 8px 14px; font-weight: 700; color: #fff; cursor: pointer; }
.ls button:disabled { opacity: .35; cursor: default; }
.ls .start { background: #238636; } .ls .stop { background: #b62324; } .ls .reset { background: #9e6a03; } .ls .apply { background: #1f6feb; margin-top: 8px; }
.ls .sps { display: grid; gap: 4px; } .ls .sps label { display: grid; grid-template-columns: 9.5rem 6rem 1fr; gap: 6px; align-items: center; font-size: .8rem; }
.ls .sps input { background: #0d1117; color: #e6edf3; border: 1px solid #30363d; border-radius: 4px; padding: 3px 5px; width: 100%; }
.ls .sps em { color: #8b949e; font-style: normal; font-size: .72rem; }
.ls .reply { margin-top: 6px; color: #8b949e; font-size: .75rem; min-height: 1em; }
.ls .log .ev { font-size: .75rem; padding: 2px 0; border-bottom: 1px solid #21262d; } .ls .log .ev span { color: #8b949e; }
.ls .ev.alarm { color: #ff7b72; } .ls .ev.warn { color: #e3b341; }
</style>
