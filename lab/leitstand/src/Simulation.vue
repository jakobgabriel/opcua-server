<template>
  <div class="sim">
    <p>These buttons change the <b>machine simulation</b> (the lab's Node-RED), not the line's control: they
      make a machine misbehave the way a real one would, and the Leitstand and dashboard show how the
      head PLC reacts.</p>
    <table>
      <tr v-for="f in faults" :key="f.code">
        <td>{{ f.m }}</td><td>{{ f.code }}</td><td>{{ f.text }}</td>
        <td><button @click="go({ machine: f.m, action: 'fault', code: f.code })">inject</button>
            <button class="c" @click="go({ machine: f.m, action: 'clear' })">clear</button></td>
      </tr>
    </table>
    <h4>Switch a PLC off (a power cut or a pulled cable): the connector reconnects when it is back</h4>
    <div class="row">
      <span v-for="m in plcs" :key="m" class="plc">{{ m }}
        <button @click="go({ machine: m, action: 'power', on: false })">off</button>
        <button class="g" @click="go({ machine: m, action: 'power', on: true })">on</button>
      </span>
    </div>
    <div class="row">
      <button class="c" @click="go({ action: 'clearall' })">clear all faults</button>
      <button @click="go({ action: 'rollchange' })">new foil roll (lamination)</button>
      <button @click="go({ action: 'bladechange' })">new saw blade (cutter)</button>
    </div>
    <div class="reply">{{ reply }}</div>
  </div>
</template>

<script>
export default {
  data () {
    return {
      reply: '',
      plcs: ['Head', 'Extruder1', 'Extruder2', 'VacuumTank', 'CoolingBath', 'Puller', 'Lamination', 'Cutter', 'Packaging'],
      faults: [
        { m: 'Extruder1', code: 101, text: 'melt pressure high' }, { m: 'Extruder1', code: 102, text: 'heater zone 3 failure' },
        { m: 'Extruder2', code: 111, text: 'motor overtemperature' }, { m: 'VacuumTank', code: 201, text: 'vacuum lost (seal leak)' },
        { m: 'VacuumTank', code: 202, text: 'water level low' }, { m: 'CoolingBath', code: 301, text: 'pump overload' },
        { m: 'Puller', code: 401, text: 'belt slip' }, { m: 'Lamination', code: 501, text: 'web break' },
        { m: 'Cutter', code: 601, text: 'saw blade jam' }, { m: 'Packaging', code: 701, text: 'strapping head error' }
      ]
    }
  },
  watch: { msg (m) { if (m && m.payload) this.reply = typeof m.payload === 'string' ? m.payload : JSON.stringify(m.payload) } },
  methods: { go (payload) { this.reply = '…'; this.send({ payload }) } }
}
</script>

<style>
.sim { font-family: system-ui, sans-serif; font-size: .85rem; }
.sim table { border-collapse: collapse; } .sim td { padding: 3px 8px; border-bottom: 1px solid #eaeef2; }
.sim button { border: 0; border-radius: 5px; padding: 4px 10px; margin: 2px; background: #b62324; color: #fff; cursor: pointer; }
.sim button.c { background: #57606a; } .sim button.g { background: #238636; }
.sim .plc { display: inline-block; margin: 2px 10px 2px 0; } .sim h4 { margin: 12px 0 4px; font-size: .85rem; } .sim .row { margin-top: 10px; } .sim .reply { margin-top: 8px; color: #57606a; }
</style>
