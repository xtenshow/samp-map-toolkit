local ffi = require 'ffi'
local imgui = require 'mimgui'
local inicfg = require 'inicfg'
local encoding = require 'encoding'
encoding.default = 'CP1252'
local u8 = encoding.UTF8

ffi.cdef[[
int __cdecl Recorder_Start(int width, int height, int fps, int bitrate, int audio);
void __cdecl Recorder_Stop(void);
void __cdecl Recorder_Pause(int pause);
int __cdecl Recorder_IsReady(void);
int __cdecl Recorder_IsRecording(void);
int __cdecl Recorder_IsPaused(void);
unsigned int __cdecl Recorder_GetDropped(void);
unsigned int __cdecl Recorder_GetWritten(void);
int __cdecl Recorder_IsTSDC(void);
unsigned int __cdecl Recorder_GetTSDCMaxPresentUs(void);
unsigned int __cdecl Recorder_GetTSDCReadbackAvgUs(void);
long long __cdecl Recorder_GetElapsedMs(void);
void __cdecl Recorder_GetLastError(char* output, int length);
]]

local defaults = { video = { resolution = 0, fps = 0, bitrate = 700, audio = true } }
local config = inicfg.load(defaults, 'SA-MP-Recorder') or defaults
local menuOpen = imgui.new.bool(false)
local resolution = imgui.new.int(math.max(0, math.min(3, config.video.resolution or 0)))
local fpsIndex = imgui.new.int(math.max(0, math.min(4, config.video.fps or 0)))
local bitrate = imgui.new.int(config.video.bitrate or 700)
local audioEnabled = imgui.new.bool(config.video.audio ~= false)

local resolutionNames = ffi.new('const char*[4]', {
    u8'640 x 360', u8'854 x 480', u8'1280 x 720', u8'1920 x 1080'
})
local fpsNames = ffi.new('const char*[5]', { '15', '20', '24', '30', '60' })
local widths = { 640, 854, 1280, 1920 }
local heights = { 360, 480, 720, 1080 }
local fpsValues = { 15, 20, 24, 30, 60 }
local recorder, loadError

local function loadCore()
    if recorder then return true end
    local path = getGameDirectory() .. '\\SA-MP-Recorder.asi'
    local ok, result = pcall(ffi.load, path)
    if ok then
        recorder = result
        loadError = nil
        return true
    end
    loadError = tostring(result)
    return false
end

local function saveConfig()
    config.video.resolution = resolution[0]
    config.video.fps = fpsIndex[0]
    config.video.bitrate = bitrate[0]
    config.video.audio = audioEnabled[0]
    inicfg.save(config, 'SA-MP-Recorder')
end

local function lastError()
    if not recorder then return loadError or 'ASI core is not loaded' end
    local buffer = ffi.new('char[512]')
    recorder.Recorder_GetLastError(buffer, 512)
    local value = ffi.string(buffer)
    return value ~= '' and value or 'No error information available'
end

local function chat(message)
    if isSampAvailable() then
        sampAddChatMessage('{78C8FF}[Recorder] {FFFFFF}' .. tostring(message), -1)
    end
end

local function formatTime(milliseconds)
    local seconds = math.floor(tonumber(milliseconds) / 1000)
    return string.format('%02d:%02d:%02d', math.floor(seconds / 3600), math.floor(seconds / 60) % 60, seconds % 60)
end

imgui.OnFrame(
    function() return menuOpen[0] end,
    function()
        imgui.SetNextWindowSize(imgui.ImVec2(390, 350), imgui.Cond.FirstUseEver)
        imgui.Begin(u8'SA-MP Recorder', menuOpen)

        local ready = recorder and recorder.Recorder_IsReady() ~= 0
        local recording = recorder and recorder.Recorder_IsRecording() ~= 0
        local paused = recorder and recorder.Recorder_IsPaused() ~= 0

        if ready then
            imgui.TextColored(imgui.ImVec4(0.35, 0.85, 0.48, 1.0), u8'Capture Engine: READY')
        else
            imgui.TextColored(imgui.ImVec4(1.0, 0.60, 0.25, 1.0), u8'Capture Engine: INITIALIZING')
        end
        imgui.Separator()
        imgui.Text(u8'VIDEO SETTINGS')
        imgui.Combo(u8'Recording resolution', resolution, resolutionNames, 4)
        imgui.Combo(u8'Frame rate', fpsIndex, fpsNames, 5)
        imgui.SliderInt(u8'Video bitrate (Kbps)', bitrate, 300, 12000)
        imgui.Checkbox(u8'Record system audio', audioEnabled)
        imgui.TextDisabled(u8'Performance profile CSV is saved beside the MP4.')
        imgui.Separator()

        if recording then
            imgui.TextColored(imgui.ImVec4(1.0, 0.28, 0.28, 1.0), u8'RECORDING  ' .. formatTime(recorder.Recorder_GetElapsedMs()))
            imgui.Text(u8'Frames queued: ' .. tostring(recorder.Recorder_GetWritten()))
            imgui.Text(u8'Dropped frames: ' .. tostring(recorder.Recorder_GetDropped()))
            local tsdcActive = recorder.Recorder_IsTSDC() ~= 0
            imgui.Text(u8'Capture path: ' .. (tsdcActive and 'TSDC Deferred' or 'Compatibility'))
            if tsdcActive then
                imgui.Text(u8'Max Present work: ' .. tostring(recorder.Recorder_GetTSDCMaxPresentUs()) .. ' us')
                imgui.Text(u8'Avg stripe transfer: ' .. tostring(recorder.Recorder_GetTSDCReadbackAvgUs()) .. ' us')
            end
            if imgui.Button(paused and u8'RESUME' or u8'PAUSE', imgui.ImVec2(120, 34)) then
                recorder.Recorder_Pause(paused and 0 or 1)
            end
            imgui.SameLine()
            if imgui.Button(u8'SAVE & STOP', imgui.ImVec2(140, 34)) then
                recorder.Recorder_Stop()
                chat('Stop handled. Check the Recordings folder.')
            end
        else
            if imgui.Button(u8'S T A R T   R E C O R D I N G', imgui.ImVec2(-1, 38)) then
                saveConfig()
                if not recorder then loadCore() end
                if recorder and ready then
                    local result = recorder.Recorder_Start(
                        widths[resolution[0] + 1], heights[resolution[0] + 1],
                        fpsValues[fpsIndex[0] + 1], bitrate[0], audioEnabled[0] and 1 or 0
                    )
                    if result ~= 0 then chat('Recording started.') else chat(lastError()) end
                else
                    chat('ASI core is not ready. Check the game folder and try again.')
                end
            end
        end

        imgui.Separator()
        if not ready then
            imgui.TextWrapped(u8'Waiting for the Direct3D9 hook. This may take a few seconds after the game starts.')
        end
        imgui.TextDisabled(u8'Type /record to close this window')
        imgui.End()
    end
)

function main()
    repeat wait(100) until isSampAvailable()
    loadCore()
    sampRegisterChatCommand('record', function()
        menuOpen[0] = not menuOpen[0]
    end)
    chat('Loaded. Type /record to open the recorder menu.')
    while true do
        wait(1000)
        if not recorder then loadCore() end
    end
end