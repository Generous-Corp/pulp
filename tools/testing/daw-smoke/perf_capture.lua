-- REAPER startup script for the perf capture (tools/testing/daw-smoke/reaper_perf_capture.py).
--
-- Mutes the master, keeps the transport stopped, then walks a fixed scenario and
-- journals each step so the Python driver can attribute its OS process samples:
--   cold: insert the plug-in on track 1 (first instance in a fresh process),
--         settle, optionally open its editor, settle, close the editor;
--   warm: insert a second instance on track 2 while the first stays alive (so
--         the process-wide caches are warm and the trace session is not
--         restarted), settle, optionally open its editor.
-- Then it writes FX_SHOWN to PULP_DAW_SMOKE_STATUS; the driver measures the idle
-- window after that. With PULP_PERF_EMPTY=1 it inserts nothing: that run is the
-- REAPER-with-no-plug-in baseline.
--
-- Journal lines: "<event> t=<seconds> [wall_ms=<ms>] [open=<0|1>]". wall_ms is
-- REAPER's own timing around the API call; it is wall clock and noisy.
local fx_name = os.getenv("PULP_DAW_SMOKE_FX") or ""
local status_path = os.getenv("PULP_DAW_SMOKE_STATUS")
local journal_path = os.getenv("PULP_PERF_JOURNAL")
local open_editor = os.getenv("PULP_PERF_OPEN_EDITOR") == "1"
local empty = os.getenv("PULP_PERF_EMPTY") == "1"
local settle = tonumber(os.getenv("PULP_PERF_SETTLE") or "2") or 2

local function journal(line)
  if not journal_path then return end
  local f = io.open(journal_path, "a")
  if f then
    f:write(line .. " t=" .. string.format("%.4f", reaper.time_precise()) .. "\n")
    f:close()
  end
end

local function finish(status)
  if status_path then
    local f = io.open(status_path, "w")
    if f then f:write(status); f:close() end
  end
end

reaper.OnStopButton()
reaper.SetMediaTrackInfo_Value(reaper.GetMasterTrack(0), "B_MUTE", 1)

local function track(index)
  while reaper.CountTracks(0) <= index do
    reaper.InsertTrackAtIndex(reaper.CountTracks(0), true)
  end
  local tr = reaper.GetTrack(0, index)
  reaper.SetMediaTrackInfo_Value(tr, "B_MUTE", 1)
  return tr
end

local function insert(tr, label)
  journal(label .. "_loading")
  local t0 = reaper.time_precise()
  local fx = reaper.TrackFX_AddByName(tr, fx_name, false, -1)
  local dt = (reaper.time_precise() - t0) * 1000.0
  if fx < 0 then
    journal(label .. "_not_found")
    return nil
  end
  journal(label .. "_loaded wall_ms=" .. string.format("%.3f", dt))
  return fx
end

local function show(tr, fx, label)
  journal(label .. "_editor_opening")
  local t0 = reaper.time_precise()
  reaper.TrackFX_Show(tr, fx, 3)
  local dt = (reaper.time_precise() - t0) * 1000.0
  local is_open = reaper.TrackFX_GetOpen(tr, fx) and 1 or 0
  journal(label .. "_editor_shown wall_ms=" .. string.format("%.3f", dt) .. " open=" .. is_open)
end

-- A tiny scheduler over reaper.defer: each step runs once `settle` seconds
-- after the previous one, so REAPER's main loop keeps running between steps.
local steps = {}
local function after_settle(fn) steps[#steps + 1] = fn end

local cold_tr, cold_fx, warm_tr, warm_fx

if empty then
  after_settle(function() journal("empty_ready") end)
else
  after_settle(function()
    cold_tr = track(0)
    cold_fx = insert(cold_tr, "cold")
    if cold_fx == nil then finish("FX_NOT_FOUND"); return false end
  end)
  if open_editor then
    after_settle(function() show(cold_tr, cold_fx, "cold") end)
    after_settle(function()
      reaper.TrackFX_Show(cold_tr, cold_fx, 2)
      journal("cold_editor_closed")
    end)
  end
  after_settle(function()
    warm_tr = track(1)
    warm_fx = insert(warm_tr, "warm")
    if warm_fx == nil then finish("FX_NOT_FOUND"); return false end
  end)
  if open_editor then
    after_settle(function() show(warm_tr, warm_fx, "warm") end)
  end
end

local index = 1
local due = reaper.time_precise()
local function tick()
  if reaper.time_precise() >= due then
    local step = steps[index]
    if step == nil then
      journal("scenario_done")
      finish("FX_SHOWN editor=" .. (open_editor and "1" or "0"))
      return
    end
    if step() == false then return end
    index = index + 1
    due = reaper.time_precise() + settle
  end
  reaper.defer(tick)
end

journal("script_started")
reaper.defer(tick)
