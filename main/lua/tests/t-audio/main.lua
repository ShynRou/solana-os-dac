-- Regression test (not shipped): the audio module's Lua surface. Needs a DAC
-- (or the emulator). Lines start "t-audio"; the last is "t-audio done".
local function check(name, ok, extra)
  print(("t-audio %s %s%s"):format(ok and "PASS" or "FAIL", name, extra and (" " .. tostring(extra)) or ""))
end
ui.label(8, 8, "t-audio: see the console", {size = 12})

if not audio.available() then
  print("t-audio SKIP no DAC")
  print("t-audio done")
  return
end

check("init", audio.init{rate = 32000, channels = 2} == true)
local lead = audio.synth{wave = "saw", adsr = {5, 50, 0.7, 100}, filter = {cutoff = 0.5, res = 0.2}}
check("synth handle", math.type(lead) == "integer" and lead > 0, lead)
check("synth bad wave", not pcall(audio.synth, {wave = "fm"}))
for _, nz in ipairs{"white", "pink", "brown", "metallic", "digital"} do
  check("noise " .. nz, math.type(audio.synth{wave = "noise", noise = nz}) == "integer")
end
check("noise shorthand", math.type(audio.synth{wave = "metallic"}) == "integer")
check("bad noise", not pcall(audio.synth, {wave = "noise", noise = "blue"}))
local poly = audio.synth{wave = "pulse", voices = 3, adsr = {5, 50, 0.7, 100}}
check("voices", math.type(poly) == "integer")
check("mono legato", math.type(audio.synth{wave = "saw", mono = true, legato = true}) == "integer")
check("voices range", math.type(audio.synth{voices = 24}) == "integer" and not pcall(audio.synth, {voices = 25}))
check("square wave", math.type(audio.synth{wave = "square"}) == "integer")
check("fm, tilt, lfo phase, bits, echo, reserve", math.type(audio.synth{
  wave = "saw", bits = 8, echo = 120, reserve = 4, fm = {ratio = 1.5, depth = 0.3},
  filter = {mode = "tilt", cutoff = 0.5, tilt = -0.5}, lfo = {rate = 200, vibrato = 2.6, tremolo = 0.5, phase = 180}}) == "integer")
check("bad filter mode", not pcall(audio.synth, {filter = {mode = "band"}}))
local b, err = audio.bank{{file = "nope.wav"}}
check("bank missing file", b == nil and tostring(err):find("nope.wav", 1, true) ~= nil, err)
check("assign", audio.assign(0, lead) == true)
check("channel range", not pcall(audio.assign, 16, lead))
local n = audio.note_on(0, 60, 100, 0, {cutoff = 0.8, pan = -0.5})
check("note handle", math.type(n) == "integer" and n >= 0x40000000, n)
check("note_param", audio.note_param(n, "resonance", 0.5) == true)
check("note_ramp", audio.note_ramp(n, "cutoff", 0.2, 300) == true)
check("unknown param", not pcall(audio.param, 0, "nope", 1))
check("bundle names", not pcall(audio.note_on, 0, 61, 100, 0, {wobble = 1}))
check("param", audio.param(0, "cutoff", 0.6) == true)
for _, name in ipairs{"fm_ratio", "fm_depth", "tilt", "lfo_phase", "bits", "echo"} do
  check("param " .. name, audio.param(0, name, name == "bits" and 8 or 0.5) == true)
end
check("cc", audio.cc(0, 74, 90) == true)
check("bend", audio.bend(0, 0.5) == true)
check("nrpn", audio.nrpn(0, 1, 40) == true)
check("map_cc", audio.map_cc(0, 16, "vibrato_rate", 0.1, 12) == true)
local g0 = audio.transport{bpm = 120, beats = 4}      -- ppqn left out: the default is 960
local g = audio.grid()
check("grid", g.bar == 3840 and g.beat == 960 and g.ppqn == 960 and math.abs(g.bpm - 120) < 0.01,
  ("%d %d %d %.2f"):format(g.bar, g.beat, g.ppqn, g.bpm))
local at = audio.insert(1, {{0, "note", 48, 100, 480}, {960, "cc", 74, 30}, {1920, "param", "cutoff", 0.4}},
                        {quant = "bar"})
check("insert on the bar", math.type(at) == "integer" and at % g.bar == 0, at)
check("bad item", not pcall(audio.insert, 1, {{0, "chord"}}))
check("note item params", math.type(audio.insert(1, {{0, "note", 60, 100, 480, params = {cutoff = 0.4, tilt = -1, echo = 240}}},
                                                   {quant = "tick"})) == "integer")
check("note item chord", math.type(audio.insert(1, {{0, "note", {60, 64, 67}, 100, 480, mode = "arp", step = 120}},
                                                 {quant = "now"})) == "integer")
check("note item slide", math.type(audio.insert(1, {{0, "note", {60, 72}, 100, 480, mode = "slide"}})) == "integer")
check("note item too many notes", not pcall(audio.insert, 1, {{0, "note", {60, 61, 62, 63, 64}, 100, 480}}))
check("note item bad mode", not pcall(audio.insert, 1, {{0, "note", {60, 61}, 100, 480, mode = "strum"}}))
check("stop channel", math.type(audio.stop{channel = 1}) == "integer")
check("mute", audio.mute(1, true) == true and audio.mute(1, false) == true)
check("level", audio.level(1, 0.5) == true)
check("configure", audio.configure{channels = {{channel = 4, wave = "square"}, {channel = 5, wave = "saw", bits = 4}}} == true)
check("configure bad", not pcall(audio.configure, {channels = {}}))
check("transport freeze", audio.transport{run = false} == true)
check("stats while frozen", audio.stats().transport_running == false)
check("transport reset", audio.transport{reset = true} == true)
check("transport resume", audio.transport{run = true} == true)
check("tempo now", math.type(audio.transport{bpm = 150, quant = "now"}) == "integer")
audio.transport{bpm = 120}
audio.transport{ppqn = 480}                -- an explicit ppqn is honored
g = audio.grid()
check("explicit ppqn", g.ppqn == 480 and g.beat == 480 and g.bar == 1920, ("%d %d %d"):format(g.ppqn, g.beat, g.bar))
audio.transport{ppqn = 960}
check("ppqn back to 960", audio.grid().bar == 3840)
audio.assign(3, poly)
local chord = audio.chord(3, {48, 52, 55, 60, 64}, 90, 0, 20)
check("chord handles", type(chord) == "table" and #chord == 5 and math.type(chord[1]) == "integer", chord and #chord)
check("chord off", audio.note_off(chord, 300) == true)
check("chord empty", not pcall(audio.chord, 3, {}))
local before = audio.stats().dropped_events
for i = 1, 1000 do audio.cc(2, 1, i % 128) end
local after = audio.stats().dropped_events
check("flood counts drops", after > before, after - before)
check("stats tostring", tostring(audio.stats()):find("underruns", 1, true) ~= nil)

local t0, c0, waited, done = nil, nil, 0, false
function on_tick(ms)
  if done then return end
  waited = waited + ms
  if not t0 then t0, c0 = waited, audio.clock() return end
  if waited < 600 then return end
  local s = audio.stats()
  check("running", s.running and s.rate == 32000 and s.channels == 2)
  check("stats fields", s.timeline_size >= 256 and s.timeline_free <= s.timeline_size and s.voices_stolen ~= nil
    and s.echo_dropped ~= nil and s.transport_running == true)
  check("voices", s.voices_active >= 1, s.voices_active)
  check("clock moves", audio.clock() > c0, audio.clock() - c0)
  check("heard behind clock", audio.heard() <= audio.clock())
  check("note_off handle", audio.note_off(n, 0) == true)
  check("all_off", audio.all_off(true) == true)
  print("t-audio stats " .. tostring(s))
  print("t-audio done")
  done = true
end
