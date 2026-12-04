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
void __cdecl Recorder_SetUseTSDC(int enable);
unsigned int __cdecl Recorder_GetTSDCMaxPresentUs(void);
unsigned int __cdecl Recorder_GetTSDCReadbackAvgUs(void);
long long __cdecl Recorder_GetElapsedMs(void);
void __cdecl Recorder_GetLastError(char* output, int length);
]]

-- Browser launch is optional. The channel URL is also shown in chat if ShellExecute is unavailable.
pcall(ffi.cdef, [[
void* __stdcall ShellExecuteA(void* hwnd, const char* operation, const char* file,
                              const char* parameters, const char* directory, int showCmd);
]])
local shell32
pcall(function() shell32 = ffi.load('Shell32') end)

local defaults = {
    video = { resolution = 2, fps = 3, bitrate = 5000, audio = true, tsdc = false }
}
local config = inicfg.load(defaults, 'SA-MP-Recorder') or defaults
local menuOpen = imgui.new.bool(false)
local resolution = imgui.new.int(math.max(0, math.min(3, config.video.resolution or 2)))
local fpsIndex = imgui.new.int(math.max(0, math.min(4, config.video.fps or 3)))
local bitrate = imgui.new.int(math.max(300, math.min(12000, config.video.bitrate or 5000)))
local audioEnabled = imgui.new.bool(config.video.audio ~= false)
local useTsdc = imgui.new.bool(config.video.tsdc == true)

local resolutionNames = ffi.new('const char*[4]', {
    u8'640 × 360', u8'854 × 480', u8'1280 × 720', u8'1920 × 1080'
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
    style.WindowRounding = 12
    style.ChildRounding = 10
    style.FrameRounding = 7
    style.PopupRounding = 8
    style.ScrollbarRounding = 9
    style.GrabRounding = 7
    style.WindowBorderSize = 1
    style.ChildBorderSize = 1
    style.FrameBorderSize = 0
    style.WindowPadding = imgui.ImVec2(17, 15)
    style.FramePadding = imgui.ImVec2(10, 8)
    style.ItemSpacing = imgui.ImVec2(8, 9)
    style.ItemInnerSpacing = imgui.ImVec2(7, 6)

    local c = style.Colors
    c[imgui.Col.Text] = color(0.94, 0.92, 0.93)
    c[imgui.Col.TextDisabled] = color(0.55, 0.51, 0.54)
    c[imgui.Col.WindowBg] = color(0.055, 0.052, 0.063, 0.98)
    c[imgui.Col.ChildBg] = color(0.085, 0.068, 0.078, 1.0)
    c[imgui.Col.PopupBg] = color(0.075, 0.060, 0.070, 0.98)
    c[imgui.Col.Border] = color(0.31, 0.12, 0.16, 0.72)
    c[imgui.Col.FrameBg] = color(0.15, 0.09, 0.105, 1.0)
    c[imgui.Col.FrameBgHovered] = color(0.28, 0.105, 0.135, 1.0)
    c[imgui.Col.FrameBgActive] = color(0.36, 0.115, 0.15, 1.0)
    c[imgui.Col.TitleBg] = color(0.075, 0.050, 0.062, 1.0)
    c[imgui.Col.TitleBgActive] = color(0.16, 0.055, 0.080, 1.0)
    c[imgui.Col.ScrollbarBg] = color(0.045, 0.04, 0.05, 0.5)
    c[imgui.Col.ScrollbarGrab] = color(0.36, 0.12, 0.17, 0.8)
    c[imgui.Col.ScrollbarGrabHovered] = color(0.56, 0.15, 0.22, 1.0)
    c[imgui.Col.CheckMark] = color(1.0, 0.30, 0.39)
    c[imgui.Col.SliderGrab] = color(0.83, 0.17, 0.27)
    c[imgui.Col.SliderGrabActive] = color(1.0, 0.30, 0.39)
    c[imgui.Col.Button] = color(0.37, 0.075, 0.12, 1.0)
    c[imgui.Col.ButtonHovered] = color(0.57, 0.10, 0.17, 1.0)
    c[imgui.Col.ButtonActive] = color(0.72, 0.14, 0.22, 1.0)
    c[imgui.Col.Header] = color(0.34, 0.075, 0.12, 0.9)
    c[imgui.Col.HeaderHovered] = color(0.52, 0.10, 0.16, 1.0)
    c[imgui.Col.HeaderActive] = color(0.62, 0.12, 0.19, 1.0)
    c[imgui.Col.Separator] = color(0.32, 0.12, 0.16, 0.75)
    c[imgui.Col.SeparatorHovered] = color(0.75, 0.20, 0.28, 1.0)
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
        sampAddChatMessage('{E94B5B}[TENSHO] {FFFFFF}' .. tostring(message), -1)
    end
end

local function formatTime(milliseconds)
    local seconds = math.floor(tonumber(milliseconds) / 1000)
    return string.format('%02d:%02d:%02d', math.floor(seconds / 3600), math.floor(seconds / 60) % 60, seconds % 60)
end

local function openChannel()
    local opened = false
    if shell32 then
        local ok = pcall(function()
            shell32.ShellExecuteA(nil, 'open', 'https://t.me/TenshoRecords', nil, nil, 1)
        end)
        opened = ok
    end
    if not opened then
        chat('Tensho Records: t.me/TenshoRecords')
    end
end

local function redButton(label, size)
    imgui.PushStyleColor(imgui.Col.Button, color(0.62, 0.075, 0.14, 1.0))
    imgui.PushStyleColor(imgui.Col.ButtonHovered, color(0.79, 0.10, 0.19, 1.0))
    imgui.PushStyleColor(imgui.Col.ButtonActive, color(0.90, 0.14, 0.24, 1.0))
    local clicked = imgui.Button(label, size)
    imgui.PopStyleColor(3)
    return clicked
end

imgui.OnFrame(
    function() return menuOpen[0] end,
    function()
        local pulse = (math.sin(os.clock() * 2.4) + 1.0) * 0.5
        local ready = recorder and recorder.Recorder_IsReady() ~= 0
        local recording = recorder and recorder.Recorder_IsRecording() ~= 0
        local paused = recorder and recorder.Recorder_IsPaused() ~= 0
        local accent = color(0.83 + pulse * 0.14, 0.13 + pulse * 0.08, 0.22 + pulse * 0.08)

        imgui.SetNextWindowSize(imgui.ImVec2(420, 530), imgui.Cond.FirstUseEver)
        local io = imgui.GetIO()
        imgui.SetNextWindowPos(imgui.ImVec2(io.DisplaySize.x * 0.5, io.DisplaySize.y * 0.5),
            imgui.Cond.FirstUseEver, imgui.ImVec2(0.5, 0.5))
        imgui.Begin(u8'TENSHO RECORDER  |  IN-GAME STUDIO', menuOpen)

        -- Minimal text-only brand header (no external image assets).
        imgui.BeginGroup()
        imgui.TextColored(accent, u8'TENSHO RECORDER')
        imgui.TextDisabled(u8'Capture your moments. Stay in-game.')
        if ready then
            imgui.TextColored(color(0.35, 0.82, 0.52), u8'●  CAPTURE ENGINE ONLINE')
        else
            imgui.TextColored(color(0.95, 0.60, 0.25), u8'●  INITIALIZING GAME HOOK')
        end
        imgui.EndGroup()

        imgui.Spacing()
        imgui.Separator()
        imgui.Spacing()

        if recording then
            imgui.BeginChild('##recording_status', imgui.ImVec2(0, 104), true)
            local dotAlpha = 0.45 + pulse * 0.55
            imgui.TextColored(color(1.0, 0.20, 0.28, dotAlpha), u8'●')
            imgui.SameLine()
            imgui.TextColored(color(1.0, 0.32, 0.39), paused and u8'RECORDING PAUSED' or u8'RECORDING LIVE')
            imgui.SameLine()
            imgui.TextDisabled(u8'  •  MP4')
            imgui.Text(formatTime(recorder.Recorder_GetElapsedMs()))
            imgui.TextDisabled(u8'Frames written: ' .. tostring(recorder.Recorder_GetWritten()) ..
                u8'     Dropped: ' .. tostring(recorder.Recorder_GetDropped()))
            imgui.EndChild()

            imgui.Spacing()
            local half = (imgui.GetContentRegionAvail().x - 8) * 0.5
            if imgui.Button(paused and u8'▶  RESUME' or u8'Ⅱ  PAUSE', imgui.ImVec2(half, 38)) then
                recorder.Recorder_Pause(paused and 0 or 1)
            end
            imgui.SameLine()
            if redButton(u8'■  SAVE & STOP', imgui.ImVec2(half, 38)) then
                recorder.Recorder_Stop()
                chat('Stop requested. Finalizing your MP4…')
            end
        else
            imgui.TextColored(color(0.90, 0.36, 0.43), u8'RECORDING SETTINGS')
            imgui.Combo(u8'Recording resolution', resolution, resolutionNames, 4)
            imgui.Combo(u8'Frame rate', fpsIndex, fpsNames, 5)
            imgui.SliderInt(u8'Video bitrate', bitrate, 300, 12000, u8'%d Kbps')
            imgui.Checkbox(u8'Record system audio', audioEnabled)

            if imgui.CollapsingHeader(u8'Advanced capture options') then
                imgui.Checkbox(u8'Experimental TSDC capture', useTsdc)
                imgui.TextWrapped(u8'Keep this disabled for the default asynchronous ring-buffer path. TSDC is experimental and may behave differently across GPU drivers.')
            end

            imgui.Spacing()
            if redButton(u8'●  START RECORDING', imgui.ImVec2(-1, 42)) then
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
                    chat('Capture engine is not ready yet. Please try again in a moment.')
                end
            end
        end

        imgui.Spacing()
        imgui.Separator()
        imgui.Spacing()

        -- Telegram channel card
        imgui.BeginChild('##tensho_channel', imgui.ImVec2(0, 78), true)
        imgui.BeginGroup()
        imgui.TextColored(color(0.94, 0.36, 0.43), u8'TENSHO RECORDS')
        imgui.TextDisabled(u8'SAMP clips  •  edits  •  projects')
        imgui.Text(u8'@TenshoRecords')
        imgui.EndGroup()
        imgui.SameLine()
        if redButton(u8'OPEN TELEGRAM', imgui.ImVec2(122, 34)) then
            openChannel()
        end
        imgui.EndChild()

        imgui.Spacing()
        if not ready then
            imgui.TextWrapped(u8'The D3D9 capture hook is still initializing. The menu will become ready automatically.')
        else
            imgui.TextDisabled(u8'Clips are saved to GTA San Andreas\\Recordings')
        end
        imgui.TextDisabled(u8'Type /record to hide this panel  •  v3.1')
        imgui.End()

    end
)

function main()
    repeat wait(100) until isSampAvailable()
    loadCore()
    sampRegisterChatCommand('record', function()
        menuOpen[0] = not menuOpen[0]
    end)
    chat('In-game screen recorder by Tensho is ready.')
    chat('Type /record to open the recording studio.')
    while true do
        wait(1000)
        if not recorder then loadCore() end
    end
end