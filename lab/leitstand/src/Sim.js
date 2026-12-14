// The Simulation page: faults and maintenance in the machine simulation (lab Node-RED), over its
// HTTP API. Not part of the line's control path.
msg.url = (env.get("SIM_URL") || "http://nodered:1880") + "/sim/action";
msg.method = "POST";
msg.headers = { "Content-Type": "application/json" };
return msg;
