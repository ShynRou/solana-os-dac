-- Audio test (Lua): a button-driven check of the audio module.
--
--   UP / DOWN     pick a test          SELECT   run it
--   LEFT / RIGHT  app volume           CANCEL   exit
--
-- Tests: a held 440 Hz sine, a synth scale, the five waveforms, a chord, a
-- filter sweep on one note, a noise drum fill and the bundled demo song
-- (music/demo.mid). The top lines show audio.stats(): mixer CPU, underruns,
-- dropped events and the sample pool. Every 5 s the same line goes to the
-- serial console, starting "t-audio".
--
-- Needs permission "audio" and a badge with the TLV320DAC3100 DAC fitted and
-- firmware that has the audio module. Without them the app says so and every
-- audio call is a harmless no-op.
-- The same app in C: apps/audio-test-c.

local TAG = "t-audio"

ui.bg("bg")
ui.label(10, 4, "Audio test (Lua)", {size = 20})
local line1 = ui.label(10, 30, "", {size = 12, w = 300})
local line2 = ui.label(10, 44, "", {size = 12, w = 300})
local msg = ui.label(10, 58, "", {size = 12, w = 300, color = "dim"})

local volume = 0.8
local tone, song, song_on = nil, nil, false
local list

local function say(text)
  msg:text(text)
  print(TAG .. " " .. text)
end

-- Channels: 0 lead (pulse), 1 bass (saw), 2 sine, 3..7 one waveform each,
-- 8 pad (saw, filter sweep), 9 noise drums. The demo song plays on 0, 1 and 9.
local function setup()
  audio.init{rate = 32000, channels = 2}
  audio.volume(volume)
  audio.assign(0, audio.synth{wave = "pulse", pw = 0.25, adsr = {5, 100, 0.6, 180},
                              lfo = {rate = 5, vibrato = 0.1, delay = 250}, volume = 0.5})
  audio.assign(1, audio.synth{wave = "saw", adsr = {2, 150, 0.6, 60},
                              filter = {cutoff = 0.4, res = 0.5, env = 0.3}, volume = 0.6})
  audio.assign(2, audio.synth{wave = "sine", adsr = {5, 0, 1, 60}, volume = 0.4})
  for i, w in ipairs({"sine", "pulse", "saw", "triangle", "noise"}) do
    audio.assign(2 + i, audio.synth{wave = w, adsr = {5, 0, 1, 80}, volume = 0.4})
  end
  audio.assign(8, audio.synth{wave = "saw", adsr = {10, 100, 0.8, 300},
                              filter = {cutoff = 0.9, res = 0.6}, volume = 0.5})
  audio.assign(9, audio.synth{wave = "noise", adsr = {1, 60, 0, 40},
                              filter = {cutoff = 0.7}, volume = 0.5})
  local err
  song, err = audio.song("music/demo.mid")
  if not song then say("song: " .. tostring(err)) end
end

local function stats_text()
  local s = audio.stats()
  line1:text(("cpu %.1f%% peak %.1f%%  underruns %d  dropped %d"):format(
    s.cpu, s.peak_cpu, s.underruns, s.dropped_events))
  line2:text(("%d Hz x%d  voices %2d  pool %d/%d KB  vol %d%%%s"):format(
    s.rate, s.channels, s.voices_active, s.pool_used // 1024,
    (s.pool_used + s.pool_free) // 1024, math.floor(volume * 100 + 0.5),
    s.dac_awake and "" or "  (DAC asleep)"))
end

local tests = {
  {"Sine 440 Hz", "on/off: a held A4", function()
    if tone then
      audio.note_off(tone)
      tone = nil
      say("tone off")
    else
      tone = audio.note_on(2, 69, 100)
      say("tone on")
    end
  end},
  {"Synth scale", "C major on the pulse lead", function()
    for i, n in ipairs({60, 62, 64, 65, 67, 69, 71, 72}) do
      audio.note_on(0, n, 100, (i - 1) * 220)
      audio.note_off(0, n, (i - 1) * 220 + 180)
    end
    say("C major scale")
  end},
  {"Waveforms", "sine, pulse, saw, triangle, noise", function()
    for i = 1, 5 do
      audio.note_on(2 + i, 60, 100, (i - 1) * 600)
      audio.note_off(2 + i, 60, (i - 1) * 600 + 450)
    end
    say("five waveforms, 0.6 s each")
  end},
  {"Chord", "C major 7, strummed", function()
    local c = audio.chord(0, {48, 60, 64, 67, 71}, 90, 0, 40)
    audio.note_off(c, 1500)
    say("strummed C major 7")
  end},
  {"Filter sweep", "one note, cutoff ramp (note_ramp)", function()
    local n = audio.note_on(8, 43, 100, 0, {cutoff = 0.95})
    audio.note_ramp(n, "cutoff", 0.05, 1500)
    audio.note_off(n, 2000)
    say("the filter closes over 1.5 s")
  end},
  {"Noise drums", "a short fill", function()
    for i, n in ipairs({36, 42, 38, 42, 36, 36, 38, 42}) do
      audio.note_on(9, n, i % 2 == 1 and 110 or 80, (i - 1) * 200)
    end
    say("drum fill")
  end},
  {"Demo song", "on/off: music/demo.mid, looped", function()
    if not song then say("no song") return end
    if song_on then
      song:stop()
      song_on = false
      say("song stopped")
    else
      song:play{loop = true, quant = "now"}
      song_on = true
      say("song playing")
    end
  end},
  {"Volume", "SELECT steps 20..100%; LEFT/RIGHT fine", function()
    volume = volume >= 0.99 and 0.2 or math.min(1, volume + 0.2)
    audio.volume(volume)
    say(("volume %d%%"):format(math.floor(volume * 100 + 0.5)))
  end},
  {"All off", "silence everything", function()
    audio.all_off(false)
    audio.stop{channel = "all"}
    tone, song_on = nil, false
    say("all off")
  end},
}

local function items()
  local out = {}
  for i, t in ipairs(tests) do out[i] = {title = t[1], sub = t[2]} end
  return out
end

list = ui.list(0, 74, 320, 128, items(), {on_select = function(i)
  if audio.available() then tests[i][3]() end
end})
ui.hint("SELECT run  LEFT/RIGHT volume  CANCEL exit")

if audio.available() then
  setup()
  say("ready")
else
  line1:text("No audio DAC on this badge.")
  line2:text("Every audio call is a no-op.")
  print(TAG .. " no DAC")
end

function on_key(k, rep)
  if audio.available() and (k == "left" or k == "right") then
    volume = math.max(0, math.min(1, volume + (k == "right" and 0.1 or -0.1)))
    audio.volume(volume)
    return true
  end
  return false
end

local since_stats, since_print = 500, 0
function on_tick(ms)
  if not audio.available() then return end
  since_stats = since_stats + ms
  since_print = since_print + ms
  if since_stats >= 500 then
    since_stats = 0
    stats_text()
    if song_on then
      local g = audio.grid()
      local t = audio.heard()
      msg:text(("song: bar %d beat %d"):format(t // g.bar + 1, t % g.bar // g.beat + 1))
    end
  end
  if since_print >= 5000 then
    since_print = 0
    print(TAG .. " " .. tostring(audio.stats()))
  end
end

function on_exit()
  if audio.available() then audio.all_off(true) end
end
