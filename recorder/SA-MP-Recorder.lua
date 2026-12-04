local ffi = require 'ffi'
local imgui = require 'mimgui'
local inicfg = require 'inicfg'
local encoding = require 'encoding'

-- The visible UI uses ASCII-only labels to avoid codepage/font corruption.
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
void __cdecl Recorder_SetUseTSDC(int enable);
unsigned int __cdecl Recorder_GetTSDCMaxPresentUs(void);
unsigned int __cdecl Recorder_GetTSDCReadbackAvgUs(void);
long long __cdecl Recorder_GetElapsedMs(void);
void __cdecl Recorder_GetLastError(char* output, int length);
]]

local defaults = {
    video = { resolution = 2, fps = 3, bitrate = 5000, audio = true, tsdc = false }
}
local config = inicfg.load(defaults, 'SA-MP-Recorder') or defaults

local menuOpen = imgui.new.bool(false)
local menuOpenedAt = 0
local resolution = imgui.new.int(math.max(0, math.min(3, config.video.resolution or 2)))
local fpsIndex = imgui.new.int(math.max(0, math.min(4, config.video.fps or 3)))
local bitrate = imgui.new.int(math.max(300, math.min(12000, config.video.bitrate or 5000)))
local audioEnabled = imgui.new.bool(config.video.audio ~= false)
local useTsdc = imgui.new.bool(config.video.tsdc == true)

local resolutionNames = ffi.new('const char*[4]', {
    u8'640 x 360', u8'854 x 480', u8'1280 x 720', u8'1920 x 1080'
})
local fpsNames = ffi.new('const char*[5]', { '15 FPS', '20 FPS', '24 FPS', '30 FPS', '60 FPS' })
local widths = { 640, 854, 1280, 1920 }
local heights = { 360, 480, 720, 1080 }
local fpsValues = { 15, 20, 24, 30, 60 }

local recorder, loadError

local function color(r, g, b, a)
    return imgui.ImVec4(r, g, b, a or 1.0)
end

local function applyTheme()
    local style = imgui.GetStyle()
    style.WindowRounding = 13
    style.ChildRounding = 10
    style.FrameRounding = 7
    style.PopupRounding = 8
    style.ScrollbarRounding = 9
    style.GrabRounding = 7
    style.WindowBorderSize = 1
    style.ChildBorderSize = 1
    style.FrameBorderSize = 0
    style.WindowPadding = imgui.ImVec2(18, 16)
    style.FramePadding = imgui.ImVec2(10, 8)
    style.ItemSpacing = imgui.ImVec2(8, 9)
    style.ItemInnerSpacing = imgui.ImVec2(7, 6)

    local c = style.Colors
    c[imgui.Col.Text] = color(0.95, 0.92, 0.93)
    c[imgui.Col.TextDisabled] = color(0.57, 0.52, 0.55)
    c[imgui.Col.WindowBg] = color(0.050, 0.047, 0.056, 0.99)
    c[imgui.Col.ChildBg] = color(0.082, 0.064, 0.073, 1.0)
    c[imgui.Col.PopupBg] = color(0.073, 0.058, 0.067, 0.99)
    c[imgui.Col.Border] = color(0.34, 0.105, 0.15, 0.78)
    c[imgui.Col.FrameBg] = color(0.145, 0.083, 0.101, 1.0)
    c[imgui.Col.FrameBgHovered] = color(0.26, 0.095, 0.126, 1.0)
    c[imgui.Col.FrameBgActive] = color(0.34, 0.105, 0.145, 1.0)
    c[imgui.Col.TitleBg] = color(0.065, 0.044, 0.055, 1.0)
    c[imgui.Col.TitleBgActive] = color(0.15, 0.048, 0.073, 1.0)
    c[imgui.Col.ScrollbarBg] = color(0.04, 0.035, 0.045, 0.5)
    c[imgui.Col.ScrollbarGrab] = color(0.36, 0.105, 0.16, 0.85)
    c[imgui.Col.ScrollbarGrabHovered] = color(0.56, 0.14, 0.21, 1.0)
    c[imgui.Col.CheckMark] = color(1.0, 0.30, 0.39)
    c[imgui.Col.SliderGrab] = color(0.83, 0.17, 0.27)
    c[imgui.Col.SliderGrabActive] = color(1.0, 0.30, 0.39)
    c[imgui.Col.Button] = color(0.39, 0.067, 0.12, 1.0)
    c[imgui.Col.ButtonHovered] = color(0.59, 0.10, 0.17, 1.0)
    c[imgui.Col.ButtonActive] = color(0.73, 0.13, 0.21, 1.0)
    c[imgui.Col.Header] = color(0.34, 0.07, 0.12, 0.92)
    c[imgui.Col.HeaderHovered] = color(0.52, 0.09, 0.16, 1.0)
    c[imgui.Col.HeaderActive] = color(0.62, 0.11, 0.19, 1.0)
    c[imgui.Col.Separator] = color(0.32, 0.10, 0.15, 0.78)
    c[imgui.Col.SeparatorHovered] = color(0.75, 0.18, 0.27, 1.0)
    c[imgui.Col.PlotHistogram] = color(0.82, 0.13, 0.22, 1.0)
end

imgui.OnInitialize(function()
    applyTheme()
    imgui.GetIO().IniFilename = nil
end)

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
    config.video.tsdc = useTsdc[0]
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
        sampAddChatMessage('{EA4054}[VANTA] {FFFFFF}' .. tostring(message), -1)
    end
end

local function formatTime(milliseconds)
    local seconds = math.floor(tonumber(milliseconds) / 1000)
    return string.format('%02d:%02d:%02d',
        math.floor(seconds / 3600), math.floor(seconds / 60) % 60, seconds % 60)
end

local function redButton(label, size)
    imgui.PushStyleColor(imgui.Col.Button, color(0.61, 0.065, 0.14, 1.0))
    imgui.PushStyleColor(imgui.Col.ButtonHovered, color(0.79, 0.10, 0.19, 1.0))
    imgui.PushStyleColor(imgui.Col.ButtonActive, color(0.91, 0.14, 0.24, 1.0))
    local clicked = imgui.Button(label, size)
    imgui.PopStyleColor(3)
    return clicked
end

imgui.OnFrame(
    function() return menuOpen[0] end,
    function()
        local now = os.clock()
        local pulse = (math.sin(now * 2.15) + 1.0) * 0.5
        local ready = recorder and recorder.Recorder_IsReady() ~= 0
        local recording = recorder and recorder.Recorder_IsRecording() ~= 0
        local paused = recorder and recorder.Recorder_IsPaused() ~= 0

        -- One-shot open animation: a short fade and upward slide, then normal draggable UI.
        local animT = math.min(1.0, math.max(0.0, (now - menuOpenedAt) / 0.26))
        local eased = 1.0 - math.pow(1.0 - animT, 3.0)
        local style = imgui.GetStyle()
        local previousAlpha = style.Alpha
        style.Alpha = previousAlpha * eased

        imgui.SetNextWindowSize(imgui.ImVec2(420, 565), imgui.Cond.FirstUseEver)
        if animT < 1.0 then
            local io = imgui.GetIO()
            local yOffset = (1.0 - eased) * 20.0
            imgui.SetNextWindowPos(
                imgui.ImVec2(io.DisplaySize.x * 0.5, io.DisplaySize.y * 0.5 + yOffset),
                imgui.Cond.Always, imgui.ImVec2(0.5, 0.5))
        end

        imgui.Begin(u8'VANTA Screen Recorder', menuOpen)

        -- Brand header with a softly breathing red accent.
        local accent = color(0.87 + pulse * 0.10, 0.16 + pulse * 0.055, 0.25 + pulse * 0.06)
        imgui.TextColored(accent, u8'VANTA')
        imgui.SameLine()
        imgui.Text(u8'S C R E E N   R E C O R D E R')
        imgui.TextDisabled(u8'IN-GAME SCREEN RECORDER')
        if ready then
            imgui.TextColored(color(0.37, 0.84, 0.57), u8'ONLINE  /  READY')
        else
            imgui.TextColored(color(0.96, 0.61, 0.29), u8'WAITING FOR GAME HOOK')
        end

        -- Animated accent strip (pure UI; no capture or worker-thread work).
        imgui.PushStyleColor(imgui.Col.PlotHistogram, accent)
        imgui.ProgressBar(0.18 + pulse * 0.24, imgui.ImVec2(-1, 3), '')
        imgui.PopStyleColor()

        imgui.Spacing()
        imgui.Separator()
        imgui.Spacing()

        if recording then
            imgui.BeginChild('##recording_status', imgui.ImVec2(0, 105), true)
            local recAlpha = 0.48 + pulse * 0.52
            imgui.TextColored(color(1.0, 0.22, 0.30, recAlpha), u8'REC')
            imgui.SameLine()
            imgui.TextColored(color(1.0, 0.38, 0.45), paused and u8'PAUSED' or u8'RECORDING')
            imgui.SameLine()
            imgui.TextDisabled(u8'M P 4')
            imgui.Text(formatTime(recorder.Recorder_GetElapsedMs()))
            imgui.TextDisabled(u8'Frames written: ' .. tostring(recorder.Recorder_GetWritten()) ..
                u8'      Dropped: ' .. tostring(recorder.Recorder_GetDropped()))
            imgui.EndChild()

            imgui.Spacing()
            local half = (imgui.GetContentRegionAvail().x - 8) * 0.5
            if imgui.Button(paused and u8'RESUME' or u8'PAUSE', imgui.ImVec2(half, 38)) then
                recorder.Recorder_Pause(paused and 0 or 1)
            end
            imgui.SameLine()
            if redButton(u8'SAVE & STOP', imgui.ImVec2(half, 38)) then
                recorder.Recorder_Stop()
                chat('Stop requested. Finalizing your MP4...')
            end
        else
            imgui.TextColored(color(0.92, 0.38, 0.46), u8'RECORDING SETTINGS')
            imgui.Combo(u8'Recording resolution', resolution, resolutionNames, 4)
            imgui.Combo(u8'Frame rate', fpsIndex, fpsNames, 5)
            imgui.SliderInt(u8'Video bitrate', bitrate, 300, 12000, u8'%d Kbps')
            imgui.Checkbox(u8'Record system audio', audioEnabled)

            if imgui.CollapsingHeader(u8'Advanced capture options') then
                imgui.Checkbox(u8'Experimental TSDC capture', useTsdc)
                imgui.TextWrapped(u8'TSDC is experimental. The default asynchronous ring-buffer path is recommended for normal recording.')
            end

            imgui.Spacing()
            if redButton(u8'S T A R T   R E C O R D I N G', imgui.ImVec2(-1, 42)) then
                saveConfig()
                if not recorder then loadCore() end
                ready = recorder and recorder.Recorder_IsReady() ~= 0
                if recorder and ready then
                    recorder.Recorder_SetUseTSDC(useTsdc[0] and 1 or 0)
                    local result = recorder.Recorder_Start(
                        widths[resolution[0] + 1], heights[resolution[0] + 1],
                        fpsValues[fpsIndex[0] + 1], bitrate[0], audioEnabled[0] and 1 or 0
                    )
                    if result ~= 0 then
                        chat('Recording started. Your clip will be saved in the Recordings folder.')
                    else
                        chat(lastError())
                    end
                else
                    chat('The in-game screen recorder is not ready yet. Please try again.')
                end
            end
        end

        imgui.Spacing()
        imgui.Separator()
        imgui.Spacing()

        -- Text-only channel identity card. Deliberately non-clickable and image-free.
        imgui.BeginChild('##channel_card', imgui.ImVec2(0, 69), true)
        imgui.TextColored(color(0.94, 0.35 + pulse * 0.04, 0.43 + pulse * 0.03), u8'TENSHORECORDS')
        imgui.Text(u8'@TenshoRecords')
        imgui.SameLine()
        imgui.TextDisabled(u8'  /  SAMP CLIPS & EDITS')
        imgui.EndChild()

        imgui.Spacing()
        if not ready then
            imgui.TextWrapped(u8'Taking a moment to initialize the in-game screen recorder. The menu will update automatically.')
        else
            imgui.TextDisabled(u8'Videos are saved to GTA San Andreas\\Recordings')
        end
        imgui.TextDisabled(u8'A project by Arya  |  VANTA 1.0')
        imgui.TextDisabled(u8'T y p e  / r e c o r d  t o  h i d e')

        imgui.End()
        style.Alpha = previousAlpha
    end
)

function main()
    repeat wait(100) until isSampAvailable()
    loadCore()
    sampRegisterChatCommand('record', function()
        if not menuOpen[0] then
            menuOpenedAt = os.clock()
            menuOpen[0] = true
        else
            menuOpen[0] = false
        end
    end)
    chat('VANTA Screen Recorder is ready.')
    chat('Type /record to open the menu.')
    chat('A project by Arya.')
    while true do
        wait(1000)
        if not recorder then loadCore() end
    end
end
