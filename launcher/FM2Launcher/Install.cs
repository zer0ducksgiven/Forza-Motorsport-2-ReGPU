using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Text;

namespace FM2Launcher;

/// <summary>Where things are: the install (build\tu\fm2.exe, game\) and the user folder (Documents\fm2).</summary>
public static class Paths
{
    /// <summary>The install folder: the first folder up from the launcher that holds build\tu\fm2.exe (Windows) or
    /// fm2.exe itself (the Linux package, FM2-Linux/, with the launcher in FM2-Linux/launcher).</summary>
    public static readonly string Root = FindRoot();
    public static string Exe => File.Exists(Path.Combine(Root, "fm2.exe")) ? Path.Combine(Root, "fm2.exe") : Path.Combine(Root, "build", "tu", "fm2.exe");
    /// <summary>Linux: the Proton prefix the game runs in (as linux/release/play.sh picks it).</summary>
    public static readonly string CompatData = Environment.GetEnvironmentVariable("FM2_COMPATDATA") is { Length: > 0 } c ? c
        : Path.Combine(Environment.GetEnvironmentVariable("FM2_LINUX_HOME") is { Length: > 0 } h ? h
            : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), ".fm2-linux"), "compatdata");
    public static string GameDir => Path.Combine(Root, "game");
    public static readonly string User = FindUser();
    public static string SettingsFile => Path.Combine(User, "settings.ini");
    public static string Dlc => Path.Combine(User, "dlc");
    public static string DlcDisabled => Path.Combine(User, "dlc-disabled");
    public static string Update => Path.Combine(User, "update");

    /// <summary>Documents\fm2 in the Documents folder Windows reports (it may be moved off C:), as fm2.exe picks it
    /// (src/user_dir.cpp): if only the old %USERPROFILE%\Documents\fm2 exists, that one.</summary>
    static string FindUser()
    {
        // Linux: fm2.exe's Documents is the Proton prefix's.
        if (Platform.Linux) return Path.Combine(CompatData, "pfx", "drive_c", "users", "steamuser", "Documents", "fm2");
        var current = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.MyDocuments), "fm2");
        var old = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile), "Documents", "fm2");
        return !Directory.Exists(current) && Directory.Exists(old) ? old : current;
    }

    static string FindRoot()
    {
        for (var dir = new DirectoryInfo(AppContext.BaseDirectory); dir is not null; dir = dir.Parent)
            if (File.Exists(Path.Combine(dir.FullName, "build", "tu", "fm2.exe")) || File.Exists(Path.Combine(dir.FullName, "fm2.exe")))
                return dir.FullName;
        return Path.GetFullPath(Path.Combine(AppContext.BaseDirectory, ".."));
    }
}

/// <summary>
/// Documents\fm2\settings.ini, the file fm2.exe reads (src/settings.cpp). Keys the launcher doesn't know are
/// kept as they are.
/// </summary>
public sealed class GameSettings
{
    public string Renderer { get; set; } = "d3d12";
    public string Profile { get; set; } = "Player";
    public string Resolution { get; set; } = "1280x720";
    public string Aspect { get; set; } = "auto";
    public bool Fullscreen { get; set; }
    public bool Vsync { get; set; } = true;
    public int MaxFps { get; set; } = 60;
    public int Msaa { get; set; } = 1;
    public int Smaa { get; set; }
    public int Anisotropy { get; set; } = 16;
    // FSR 1 on the whole frame: render scale (percent per axis) and RCAS sharpening (0 off, 100 max).
    public int RenderScale { get; set; } = 100;
    public int Sharpening { get; set; }
    // How the render scale is upscaled: "fsr1", or "fsr3" / "fsr4" (experimental: the 3D scene only, rebuilt over
    // several frames; they replace MSAA and stay on at 100% as anti-aliasing).
    public string Upscaler { get; set; } = "fsr1";
    public bool Enhance { get; set; } // enhanced lighting: off and out of the launcher until the enhancements update
    public bool SkipIntro { get; set; }
    public bool XboxPrompts { get; set; }
    public bool HideShaderOverlay { get; set; } = true;
    public bool LowPerformance { get; set; }
    // AMD FSR 3 frame generation (experimental): a made frame between each two rendered ones in races. Only with
    // the fsr3 / fsr4 upscaler; the game reads it when it starts.
    public bool FrameGen { get; set; }
    public bool VramUploadRing { get; set; } // upload ring in a GPU upload heap (resizable BAR)
    public bool ThreadPinning { get; set; } = true; // main thread and GPU command processor on a core each
    public bool VertexArena { get; set; } = true; // debug: large vertex buffers kept in video memory
    public bool CustomRace { get; set; } = false; // Custom Race in the game's Arcade menu
    public bool RaceMusic { get; set; } = false; // the player's MP3s from Documents\fm2\music while driving
    public int MusicVolume { get; set; } = 40;
    public bool CarSoundMix { get; set; } // exhaust and turbo louder or quieter than the game has them
    public int ExhaustVolume { get; set; } = 100;
    public int TurboVolume { get; set; } = 100;
    public int WheelStrength { get; set; } = 50;
    public int WheelSpring { get; set; } = 50;
    public bool WheelReverse { get; set; }
    public int WheelRotation { get; set; }
    public int Language { get; set; } = 1;

    static readonly string[] Known = ["renderer", "profile", "resolution", "aspect", "fullscreen", "vsync", "max_fps", "msaa", "smaa", "anisotropy", "upscaler", "render_scale", "sharpness", "frame_generation", "enhance", "skip_intro", "xbox_prompts", "hide_shader_overlay", "low_performance", "vertex_arena", "vram_upload_ring", "thread_pinning", "custom_race", "race_music", "music_volume", "car_sound_mix", "exhaust_volume", "turbo_volume", "wheel_strength", "wheel_spring", "wheel_reverse", "wheel_rotation", "language", "settings_rev"];

    public static GameSettings Load()
    {
        var s = new GameSettings();
        var read = Read().ToList();
        // settings_rev 1 (0.9.0): the shader compile pop-up became hidden by default, so files saved
        // before it get it hidden once; the player can turn it back on.
        var old = read.Count > 0 && !read.Any(kv => kv.Key == "settings_rev");
        // settings_rev 2 (0.12.1): Linux is on Direct3D 12 by default; 0.12.0 could have written renderer=vulkan
        // without the player choosing it. fm2.exe reads older files the same way (settings.cpp).
        var rev = read.Where(kv => kv.Key == "settings_rev").Select(kv => int.TryParse(kv.Value, out var r) ? r : 0).FirstOrDefault();
        foreach (var (k, v) in read)
            switch (k)
            {
                case "renderer": s.Renderer = v == "vulkan" ? "vulkan" : "d3d12"; break;
                case "profile": s.Profile = v; break;
                case "resolution": s.Resolution = v; break;
                case "aspect": s.Aspect = v; break;
                case "fullscreen": s.Fullscreen = v == "1"; break;
                case "vsync": s.Vsync = v == "1"; break;
                case "max_fps": s.MaxFps = int.TryParse(v, out var f) ? f : 60; break;
                case "msaa": s.Msaa = int.TryParse(v, out var m) ? m : 1; break;
                case "smaa": s.Smaa = int.TryParse(v, out var sm) ? Math.Clamp(sm, 0, 4) : 0; break;
                case "anisotropy": s.Anisotropy = int.TryParse(v, out var an) ? an : 16; break;
                case "render_scale": s.RenderScale = int.TryParse(v, out var rs) ? rs : 100; break;
                case "upscaler": s.Upscaler = v is "fsr3" or "fsr4" or "off" ? v : "fsr1"; break;
                case "sharpness":
                    s.Sharpening = double.TryParse(v, System.Globalization.NumberStyles.Float, System.Globalization.CultureInfo.InvariantCulture, out var sh)
                        ? (int)Math.Round(sh * 100) : 0;
                    break;
                case "skip_intro": s.SkipIntro = v == "1"; break;
                case "xbox_prompts": s.XboxPrompts = v == "1"; break;
                case "hide_shader_overlay": s.HideShaderOverlay = v == "1"; break;
                case "low_performance": s.LowPerformance = v == "1"; break;
                case "frame_generation": s.FrameGen = v == "1"; break;
                case "vertex_arena": s.VertexArena = v != "0"; break;
                case "vram_upload_ring": s.VramUploadRing = v == "1"; break;
                case "thread_pinning": s.ThreadPinning = v != "0"; break;
                case "custom_race": s.CustomRace = v == "1"; break;
                case "race_music": s.RaceMusic = v == "1"; break;
                case "music_volume": s.MusicVolume = int.TryParse(v, out var mv) ? mv : 40; break;
                case "car_sound_mix": s.CarSoundMix = v == "1"; break;
                case "exhaust_volume": s.ExhaustVolume = int.TryParse(v, out var ev) ? ev : 100; break;
                case "turbo_volume": s.TurboVolume = int.TryParse(v, out var tv) ? tv : 100; break;
                case "wheel_strength": s.WheelStrength = int.TryParse(v, out var ws) ? ws : 50; break;
                case "wheel_spring": s.WheelSpring = int.TryParse(v, out var wp) ? wp : 50; break;
                case "wheel_reverse": s.WheelReverse = v == "1"; break;
                case "wheel_rotation": s.WheelRotation = int.TryParse(v, out var wr) ? wr : 0; break;
                case "language": s.Language = int.TryParse(v, out var l) && l > 0 ? l : 1; break;
            }
        if (old)
            s.HideShaderOverlay = true;
        if (OperatingSystem.IsLinux() && rev < 2)
            s.Renderer = "d3d12";
        // First run on an integrated GPU (an iGPU or APU, the Steam Deck): render at 77% and upscale with FSR 1,
        // lightly sharpened. Those GPUs are limited by the pixels drawn (Iris Xe 42 fps at 720p in 0.9.11). Only
        // when there is no settings file yet: a player's own choices stay.
        if (read.Count == 0 && SystemCheck.Get().Integrated)
        {
            s.RenderScale = 77;
            s.Sharpening = 25;
        }
        return s;
    }

    public void Save()
    {
        var keep = Read().Where(kv => !Known.Contains(kv.Key)).ToList();
        var profile = new string(Profile.Trim().Where(c => !char.IsControl(c) && c != '=').Take(15).ToArray());
        var sb = new StringBuilder("# Forza Motorsport 2 (fm2) settings; the launcher edits this file.\n");
        sb.Append($"renderer={(Renderer == "vulkan" ? "vulkan" : "d3d12")}\n");
        sb.Append($"profile={(profile.Length > 0 ? profile : "Player")}\n");
        sb.Append($"resolution={Resolution}\naspect={Aspect}\nfullscreen={B(Fullscreen)}\nvsync={B(Vsync)}\n");
        sb.Append($"max_fps={Math.Clamp(MaxFps, 30, 360)}\nmsaa={Msaa}\nsmaa={Math.Clamp(Smaa, 0, 4)}\nanisotropy={Anisotropy}\nenhance={B(Enhance)}\nskip_intro={B(SkipIntro)}\nxbox_prompts={B(XboxPrompts)}\nhide_shader_overlay={B(HideShaderOverlay)}\nlow_performance={B(LowPerformance)}\nvertex_arena={B(VertexArena)}\nvram_upload_ring={B(VramUploadRing)}\nthread_pinning={B(ThreadPinning)}\nlanguage={Language}\nsettings_rev=2\n");
        sb.Append($"custom_race={B(CustomRace)}\n");
        sb.Append($"race_music={B(RaceMusic)}\nmusic_volume={Math.Clamp(MusicVolume, 0, 100)}\n");
        sb.Append($"car_sound_mix={B(CarSoundMix)}\nexhaust_volume={Math.Clamp(ExhaustVolume, 0, 400)}\nturbo_volume={Math.Clamp(TurboVolume, 0, 400)}\n");
        sb.Append($"wheel_strength={Math.Clamp(WheelStrength, 0, 100)}\nwheel_spring={Math.Clamp(WheelSpring, 0, 100)}\nwheel_reverse={B(WheelReverse)}\nwheel_rotation={Math.Clamp(WheelRotation, 0, 3600)}\n");
        var scale = Math.Clamp(RenderScale, 50, 100);
        var sharp = Math.Clamp(Sharpening, 0, 100);
        // FSR 3 and 4 stay on at 100% (anti-aliasing only); FSR 1 has nothing to do there without sharpening.
        var upscaler = Upscaler is "fsr3" or "fsr4" or "off" ? Upscaler : scale < 100 || sharp > 0 ? "fsr1" : "off";
        if (upscaler == "off") sharp = 0; // Off: the picture as rendered, no sharpening pass
        sb.Append($"frame_generation={B(FrameGen)}\n");
        sb.Append($"upscaler={upscaler}\nrender_scale={scale}\nsharpness={(sharp / 100.0).ToString(System.Globalization.CultureInfo.InvariantCulture)}\n");
        foreach (var (k, v) in keep) sb.Append($"{k}={v}\n");
        Directory.CreateDirectory(Paths.User);
        File.WriteAllText(Paths.SettingsFile, sb.ToString());
    }

    static string B(bool b) => b ? "1" : "0";

    /// <summary>A setting the launcher has no field for (online_server), or "".</summary>
    public static string Value(string key) => Read().LastOrDefault(kv => kv.Key == key).Value ?? "";

    /// <summary>Sets a setting the launcher has no field for; "" removes it.</summary>
    public static void SetValue(string key, string value)
    {
        var lines = File.Exists(Paths.SettingsFile) ? File.ReadAllLines(Paths.SettingsFile).ToList() : [];
        lines.RemoveAll(l => l.IndexOf('=') is > 0 and var eq && l[..eq].Trim() == key);
        if (value.Length > 0) lines.Add($"{key}={value}");
        Directory.CreateDirectory(Paths.User);
        File.WriteAllText(Paths.SettingsFile, string.Join("\n", lines) + "\n");
    }

    static List<KeyValuePair<string, string>> Read()
    {
        var list = new List<KeyValuePair<string, string>>();
        if (!File.Exists(Paths.SettingsFile)) return list;
        foreach (var raw in File.ReadAllLines(Paths.SettingsFile))
        {
            var line = raw.Trim();
            int eq = line.IndexOf('=');
            if (line.StartsWith('#') || eq <= 0) continue;
            list.Add(new(line[..eq].Trim(), line[(eq + 1)..].Trim()));
        }
        return list;
    }
}

/// <summary>Choices the Play page offers.</summary>
public static class Options
{
    public sealed record Language(int Id, string Code, string Name);

    // XGetLanguage values the game maps to its string tables (checked by tracing the zip it opens). The disc also
    // has PL, CZ and HU tables, which the game doesn't reach through the language ID.
    public static readonly Language[] Languages =
    [
        new(1, "EN", "English"), new(3, "DE", "Deutsch"), new(4, "FR", "Français"), new(5, "ES", "Español"),
        new(6, "IT", "Italiano"), new(2, "JP", "日本語"), new(7, "KO", "한국어"), new(10, "CHS", "简体中文"), new(8, "CHT", "繁體中文"),
    ];

    /// <summary>The languages whose string table is in this install's game\Media\StringTables.</summary>
    public static IEnumerable<Language> InstalledLanguages()
    {
        var dir = Path.Combine(Paths.GameDir, "Media", "StringTables");
        if (!Directory.Exists(dir)) return Languages;
        var have = Directory.GetFiles(dir, "*.zip").Select(f => Path.GetFileNameWithoutExtension(f).ToUpperInvariant()).ToHashSet();
        return Languages.Where(l => have.Contains(l.Code));
    }

    public static readonly int[] Fps = [30, 60, 120, 144, 165, 240, 360];
    /// <summary>The game was built with the Vulkan renderer: its DirectX Shader Compiler ships beside fm2.exe.</summary>
    public static bool VulkanAvailable() => File.Exists(Path.Combine(Path.GetDirectoryName(Paths.Exe)!, "dxcompiler.dll"));
    public static readonly (string Value, string Name)[] Aspects = [("auto", "Auto (match resolution)"), ("16:9", "16:9"), ("21:9", "21:9 (experimental)"), ("32:9", "32:9 (experimental)")];
    public static readonly (int Value, string Name)[] Msaa = [(1, "Off"), (2, "2x MSAA"), (4, "4x MSAA"), (8, "8x MSAA")];
    public static readonly (int Value, string Name)[] Smaa = [(0, "Off"), (1, "Low"), (2, "Medium"), (3, "High"), (4, "Ultra")];
    public static readonly (int Value, string Name)[] RenderScale = [(100, "100% (native)"), (85, "85%"), (77, "77%"), (67, "67%"), (59, "59%"), (50, "50%")];
    public static readonly (string Value, string Name)[] Upscalers = [("off", "Off (native resolution)"), ("fsr1", "FSR 1"), ("fsr3", "FSR 3 (experimental)"), ("fsr4", "FSR 4 (experimental, AMD RX 7000 / 9000)")];
    public static readonly (int Value, string Name)[] Sharpening = [(0, "Off"), (25, "Low"), (50, "Medium"), (75, "High"), (100, "Maximum")];
    public static readonly (int Value, string Name)[] Anisotropy = [(0, "Off (trilinear)"), (2, "2x"), (4, "4x"), (8, "8x"), (16, "16x")];

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct DEVMODE
    {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmDeviceName;
        public short dmSpecVersion, dmDriverVersion, dmSize, dmDriverExtra;
        public int dmFields, dmPositionX, dmPositionY, dmDisplayOrientation, dmDisplayFixedOutput;
        public short dmColor, dmDuplex, dmYResolution, dmTTOption, dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel, dmPelsWidth, dmPelsHeight, dmDisplayFlags, dmDisplayFrequency;
        public int dmICMMethod, dmICMIntent, dmMediaType, dmDitherType, dmReserved1, dmReserved2, dmPanningWidth, dmPanningHeight;
    }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    static extern bool EnumDisplaySettingsW(string? device, int mode, ref DEVMODE dm);

    /// <summary>The primary display's modes from 1280x720 up, smallest first (as the old launcher listed them).</summary>
    public static List<string> Resolutions()
    {
        var set = new HashSet<(int, int)>();
        if (Platform.Linux)
            foreach (var (w, h) in LinuxModes())
            {
                if (w >= 1280 && h >= 720) set.Add((w, h));
            }
        else
        {
            var dm = new DEVMODE { dmSize = (short)Marshal.SizeOf<DEVMODE>() };
            for (int i = 0; EnumDisplaySettingsW(null, i, ref dm); i++)
                if (dm.dmPelsWidth >= 1280 && dm.dmPelsHeight >= 720) set.Add((dm.dmPelsWidth, dm.dmPelsHeight));
        }
        if (set.Count == 0) set.Add((1280, 720));
        return set.OrderBy(m => (long)m.Item1 * m.Item2).Select(m => $"{m.Item1}x{m.Item2}").ToList();
    }

    // Linux: the connected outputs' modes from xrandr (X11 and XWayland list them alike); without it, the common
    // 16:9 sizes. Wine offers the game the same modes.
    static IEnumerable<(int, int)> LinuxModes()
    {
        var modes = new List<(int, int)>();
        try
        {
            var psi = new ProcessStartInfo("xrandr", "--query") { RedirectStandardOutput = true, UseShellExecute = false };
            using var p = Process.Start(psi)!;
            foreach (var line in p.StandardOutput.ReadToEnd().Split('\n'))
            {
                var m = System.Text.RegularExpressions.Regex.Match(line, @"^\s+(\d+)x(\d+)\s");
                if (m.Success) modes.Add((int.Parse(m.Groups[1].Value), int.Parse(m.Groups[2].Value)));
            }
            p.WaitForExit(2000);
        }
        catch { }
        return modes.Count > 0 ? modes : [(1280, 720), (1600, 900), (1920, 1080), (2560, 1440), (3840, 2160)];
    }
}

/// <summary>Starting the game, as play.cmd does: the title update and DLC next to the install copied in first.</summary>
public static class Game
{
    public static bool Running => Platform.Linux ? RunningUnderWine() : Process.GetProcessesByName("fm2").Any(p =>
    {
        try { return string.Equals(p.MainModule?.FileName, Paths.Exe, StringComparison.OrdinalIgnoreCase); }
        catch { return true; } // can't look inside: assume it is ours
    });

    // Under Proton, fm2.exe is a wine process whose command line names it (as a Unix or a Z:\ path).
    static bool RunningUnderWine()
    {
        try
        {
            foreach (var dir in Directory.EnumerateDirectories("/proc"))
            {
                if (!int.TryParse(Path.GetFileName(dir), out var pid) || pid == Environment.ProcessId) continue;
                string cmdline;
                try { cmdline = File.ReadAllText(Path.Combine(dir, "cmdline")); } catch { continue; }
                var first = cmdline.Split('\0')[0];
                if (first.EndsWith("fm2.exe", StringComparison.OrdinalIgnoreCase)) return true;
            }
        }
        catch { }
        return false;
    }

    /// <summary>Linux: Proton as play.sh finds it: $PROTON, else Proton Experimental, 11 or 10 in Steam's libraries.</summary>
    public static string? Proton()
    {
        if (Environment.GetEnvironmentVariable("PROTON") is { Length: > 0 } set) return File.Exists(set) ? set : null;
        var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        foreach (var dir in new[] { ".local/share/Steam/steamapps/common", ".steam/steam/steamapps/common", ".var/app/com.valvesoftware.Steam/data/Steam/steamapps/common" })
            foreach (var name in new[] { "Proton - Experimental", "Proton 11.0", "Proton 10.0" })
            {
                var proton = Path.Combine(home, dir, name, "proton");
                if (File.Exists(proton)) return proton;
            }
        return null;
    }

    static ProcessStartInfo LinuxStart(string log)
    {
        var proton = Proton() ?? throw new InvalidOperationException("No Proton found: install Proton Experimental in Steam (Library, search \"Proton Experimental\"), or set PROTON to its proton script.");
        if (!File.Exists(Path.Combine(Paths.GameDir, "default.xex"))) throw new InvalidOperationException("No game files yet: run ./setup.sh with your disc image and title update first.");
        Directory.CreateDirectory(Paths.CompatData);
        var psi = new ProcessStartInfo("sh") { WorkingDirectory = Paths.Root, UseShellExecute = false };
        foreach (var a in new[] { "-c", "exec \"$0\" run \"$1\" \"$2\" > \"$3\" 2>&1", proton, Paths.Exe, Paths.GameDir, log }) psi.ArgumentList.Add(a);
        var home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
        psi.Environment["STEAM_COMPAT_CLIENT_INSTALL_PATH"] = Environment.GetEnvironmentVariable("STEAM_COMPAT_CLIENT_INSTALL_PATH") is { Length: > 0 } s ? s : Path.Combine(home, ".steam", "steam");
        psi.Environment["STEAM_COMPAT_DATA_PATH"] = Paths.CompatData;
        // Wine's own d3dcompiler_47 can't compile the renderer's shaders: the Microsoft DLL beside fm2.exe instead.
        var overrides = Environment.GetEnvironmentVariable("WINEDLLOVERRIDES");
        psi.Environment["WINEDLLOVERRIDES"] = "d3dcompiler_47=n" + (string.IsNullOrEmpty(overrides) ? "" : ";" + overrides);
        return psi;
    }

    public static void Launch(bool coldStart = false)
    {
        if (!File.Exists(Paths.Exe)) throw new InvalidOperationException($"fm2.exe isn't at {Paths.Exe}.");
        CopyMissing(Path.Combine(Paths.Root, "update"), Paths.Update);
        CopyMissing(Path.Combine(Paths.Root, "dlc"), Paths.Dlc, Paths.DlcDisabled);
        Dlc.UnpackLoose();
        CareerMod.RandomEvents.Rotate();
        ForzaPlus2.OffForRogueMode();
        Directory.CreateDirectory(Path.Combine(Paths.Root, "out"));
        var log = Path.Combine(Paths.Root, "out", "play.log");
        var psi = Platform.Linux ? LinuxStart(log) : new ProcessStartInfo("cmd.exe", $"/c \"\"{Paths.Exe}\" > \"{log}\" 2>&1\"")
        {
            WorkingDirectory = Paths.Root,
            UseShellExecute = false,
            CreateNoWindow = true,
        };
        psi.Environment["FM2_NO_LAUNCHER"] = "1"; // the settings come from settings.ini, saved by this launcher
        if (coldStart) psi.Environment["FM2_PERF"] = "1";
        var game = Process.Start(psi);
        if (game is null) return;
        // The session's play.log goes as soon as the game closes (with sharing on), not only at the next
        // launcher start: most people keep the launcher open while they play.
        game.EnableRaisingEvents = true;
        game.Exited += (_, _) =>
        {
            // Under Proton the game's stderr never reaches play.log (only Proton's own lines do): add its fm2.log.
            if (Platform.Linux)
                try { File.AppendAllText(log, File.ReadAllText(Path.Combine(Paths.Root, "fm2.log"))); } catch (IOException) { }
            _ = Reports.SendLastLogAsync();
        };
        // Windows can refuse fm2.exe itself (Smart App Control, a Device Guard policy: report #45). cmd.exe still
        // starts, so that looked like a started game: gone in moments, with no line of the game's in its log.
        if (!Platform.Linux && game.WaitForExit(2000))
        {
            string said;
            try { said = File.ReadAllText(log).Trim(); } catch (IOException) { said = ""; }
            if (!said.Contains("fm2: "))
                throw new InvalidOperationException("The game didn't start." + (said.Length > 0 ? " Windows said: " + said : "") +
                    (said.Contains("Device Guard") || said.Contains("policy")
                        ? " This is Windows blocking an unsigned program, usually Smart App Control (Windows Security > App & browser control)."
                        : ""));
        }
    }

    // robocopy /XC /XN /XO in install-content.cmd: what is already there is left alone. A DLC package the game has
    // unpacked is a folder of the same name; one switched off sits in dlc-disabled.
    static void CopyMissing(string from, string to, string? alsoIn = null)
    {
        if (!Directory.Exists(from)) return;
        foreach (var file in Directory.EnumerateFiles(from, "*", SearchOption.AllDirectories))
        {
            var rel = Path.GetRelativePath(from, file);
            var dest = Path.Combine(to, rel);
            var top = rel.Split(Path.DirectorySeparatorChar)[0]; // the package (or the file itself)
            bool Has(string dir) => File.Exists(Path.Combine(dir, top)) || Directory.Exists(Path.Combine(dir, top));
            if (File.Exists(dest) || Directory.Exists(dest)) continue;
            if (top == rel && Has(to)) continue;                         // a package the game unpacked into a folder
            if (alsoIn is not null && Has(alsoIn)) continue;             // switched off
            Directory.CreateDirectory(Path.GetDirectoryName(dest)!);
            File.Copy(file, dest);
        }
    }
}

/// <summary>The shader and pipeline caches in Documents\fm2 (what play-cold.cmd moves aside).</summary>
public static class ShaderCache
{
    public sealed record Info(bool Exists, int Shaders, long Bytes, DateTime? Built);

    static readonly string[] Dirs = ["shadercache", "shaders", Path.Combine("cache", "vulkan")];
    static readonly string[] Files = ["pipelines.bin", "pipelines.manifest", "static_shaders.bin"];

    public static Info Get()
    {
        long bytes = 0;
        int count = 0;
        DateTime? built = null;
        foreach (var d in Dirs.Select(d => Path.Combine(Paths.User, d)).Where(Directory.Exists))
            foreach (var f in new DirectoryInfo(d).EnumerateFiles("*", SearchOption.AllDirectories))
            {
                bytes += f.Length;
                if (f.Extension is ".dxbc" or ".ucode" or ".spv") count++;
                if (f.Name == "pipelines.bin" && (!built.HasValue || f.LastWriteTime > built)) built = f.LastWriteTime;
            }
        foreach (var f in Files.Select(f => new FileInfo(Path.Combine(Paths.User, f))).Where(f => f.Exists))
        {
            bytes += f.Length;
            if (f.Name == "pipelines.bin" && (!built.HasValue || f.LastWriteTime > built)) built = f.LastWriteTime;
        }
        return new Info(bytes > 0, count, bytes, built);
    }

    /// <summary>Deletes the caches; the next start rebuilds them (several minutes).</summary>
    public static void Delete()
    {
        if (Game.Running) throw new InvalidOperationException("Close the game first: it is using the shader cache.");
        foreach (var d in Dirs.Select(d => Path.Combine(Paths.User, d)).Where(Directory.Exists)) Directory.Delete(d, true);
        foreach (var f in Files.Select(f => Path.Combine(Paths.User, f)).Where(File.Exists)) File.Delete(f);
    }
}

/// <summary>DLC packages in Documents\fm2\dlc (disabled ones wait in dlc-disabled). A package is a file or an unpacked
/// folder, with a .title (its name, UTF-16) and a .license beside it.</summary>
public static class Dlc
{
    public sealed record Pack(string Id, string Name, bool Enabled, long Bytes);

    // Mods (backported cars, database patches: the same package format) live beside the DLC, marked by a .mod file,
    // listed apart.
    public static List<Pack> List() => ListAll(mods: false);
    public static List<Pack> Mods()
    {
        InstallBundled();
        return ListAll(mods: true);
    }

    // Example mods shipped with the launcher (launcher\mods, docs\modding.md): installed switched off, once. The .mod
    // file holds the bundled package's size, so a newer one replaces it (keeping on or off); Remove is remembered in
    // mods-removed.txt so it doesn't come back.
    static bool _bundledDone;
    static string Removed => Path.Combine(Paths.User, "mods-removed.txt");

    static void InstallBundled()
    {
        if (_bundledDone || Game.Running) return;
        _bundledDone = true;
        var dir = Path.Combine(AppContext.BaseDirectory, "mods");
        if (!Directory.Exists(dir)) return;
        var removed = File.Exists(Removed) ? File.ReadAllLines(Removed).Select(l => l.Trim()).ToHashSet() : [];
        foreach (var f in Directory.EnumerateFiles(dir))
        {
            var id = Path.GetFileName(f);
            if (removed.Contains(id)) continue;
            var stamp = new FileInfo(f).Length.ToString();
            var on = File.Exists(Path.Combine(Paths.Dlc, id + ".mod"));
            var marker = Path.Combine(on ? Paths.Dlc : Paths.DlcDisabled, id + ".mod");
            if (File.Exists(marker) && File.ReadAllText(marker).Trim() == stamp) continue;
            try
            {
                Directory.CreateDirectory(Paths.DlcDisabled);
                var target = File.Exists(marker) && on ? Paths.Dlc : Paths.DlcDisabled;
                Stfs.Install(f, target, true);
                File.WriteAllText(Path.Combine(target, id + ".mod"), stamp);
            }
            catch (Exception) { } // a broken bundled package mustn't stop the launcher; Add shows the error
        }
        // The career mods are built from the player's game files, not shipped: built here once, switched off.
        foreach (var mod in CareerMod.All)
            if (!removed.Contains(mod.Id) && CareerMod.Available && !mod.IsInstalled)
                try { mod.Install(); }
                catch (Exception ex) { File.AppendAllText(Path.Combine(Paths.User, "random_events_error.txt"), $"install {mod.Id}: {ex.Message}\n"); }
    }

    static List<Pack> ListAll(bool mods)
    {
        var packs = new List<Pack>();
        foreach (var (dir, enabled) in new[] { (Paths.Dlc, true), (Paths.DlcDisabled, false) })
        {
            if (!Directory.Exists(dir)) continue;
            foreach (var entry in new DirectoryInfo(dir).EnumerateFileSystemInfos())
            {
                if (entry.Extension is ".title" or ".license" or ".mod") continue;
                if (File.Exists(Path.Combine(dir, entry.Name + ".mod")) != mods) continue;
                var titleFile = Path.Combine(dir, entry.Name + ".title");
                var name = File.Exists(titleFile) ? Encoding.Unicode.GetString(File.ReadAllBytes(titleFile)).TrimEnd('\0').Trim() : entry.Name;
                long bytes = entry is FileInfo fi ? fi.Length
                    : ((DirectoryInfo)entry).EnumerateFiles("*", SearchOption.AllDirectories).Sum(f => f.Length);
                packs.Add(new Pack(entry.Name, name.Length > 0 ? name : entry.Name, enabled, bytes));
            }
        }
        return packs.OrderBy(p => p.Name, StringComparer.CurrentCultureIgnoreCase).ToList();
    }

    public static void SetEnabled(string id, bool enabled)
    {
        if (id.Contains('/') || id.Contains('\\') || id.Contains("..")) throw new ArgumentException("Not a package name.");
        if (Game.Running) throw new InvalidOperationException("Close the game first: DLC is read while it runs.");
        // Random Events and Roguelike Career share the career's machinery: one at a time.
        if (enabled && CareerMod.All.FirstOrDefault(m => m.Id == id) is { } career && career.Other.IsEnabled)
            SetEnabled(career.Other.Id, false);
        var (from, to) = enabled ? (Paths.DlcDisabled, Paths.Dlc) : (Paths.Dlc, Paths.DlcDisabled);
        Directory.CreateDirectory(to);
        foreach (var name in new[] { id, id + ".title", id + ".license", id + ".mod" })
        {
            var src = Path.Combine(from, name);
            var dst = Path.Combine(to, name);
            if (Directory.Exists(src)) Directory.Move(src, dst);
            else if (File.Exists(src)) File.Move(src, dst, true);
        }
    }

    static bool LooksLikePackage(string file)
    {
        try
        {
            using var f = File.OpenRead(file);
            var magic = new byte[4];
            return f.Read(magic, 0, 4) == 4 && Encoding.ASCII.GetString(magic) is "LIVE" or "PIRS" or "CON ";
        }
        catch (IOException) { return false; }
    }

    /// <summary>The game only reads unpacked packages, and the setup's DLC step or a file dropped into the folder leaves
    /// them as files: the launcher listed them and the game never saw them (reports #39, #44). Anything that isn't a
    /// package stays where it is.</summary>
    public static void UnpackLoose()
    {
        foreach (var dir in new[] { Paths.Dlc, Paths.DlcDisabled })
        {
            if (!Directory.Exists(dir)) continue;
            foreach (var file in Directory.GetFiles(dir))
            {
                if (Path.GetExtension(file) is ".title" or ".license" or ".mod") continue;
                if (!LooksLikePackage(file)) continue;
                // Aside first: the unpacked folder takes the file's name.
                var aside = Path.Combine(dir, ".unpacking");
                var moved = Path.Combine(aside, Path.GetFileName(file));
                try
                {
                    Directory.CreateDirectory(aside);
                    File.Move(file, moved, true);
                    Stfs.Install(moved, dir, File.Exists(file + ".mod"));
                    File.Delete(moved);
                }
                catch (Exception e) when (e is InvalidDataException or IOException or UnauthorizedAccessException)
                {
                    try { if (File.Exists(moved) && !File.Exists(file)) File.Move(moved, file); } catch (IOException) { }
                }
                try { Directory.Delete(aside); } catch (IOException) { }
            }
        }
    }

    /// <summary>Installs packages (as downloaded from Xbox Live, or backported mods): unpacked into the DLC folder the
    /// way the game reads them. Before, the package file was only copied there and the game never saw it.</summary>
    public static (int Added, List<string> Errors) Add(IEnumerable<string> files, bool mods)
    {
        if (Game.Running) throw new InvalidOperationException("Close the game first: DLC is read while it runs.");
        Directory.CreateDirectory(Paths.Dlc);
        int added = 0;
        var errors = new List<string>();
        foreach (var f in files.Where(File.Exists))
        {
            try
            {
                Stfs.Install(f, Paths.Dlc, mods);
                added++;
            }
            catch (Exception ex) { errors.Add($"{Path.GetFileName(f)}: {ex.Message}"); }
        }
        return (added, errors);
    }

    /// <summary>Deletes an installed pack and its files (the Mods panel's Remove).</summary>
    public static void Remove(string id)
    {
        if (id.Contains('/') || id.Contains('\\') || id.Contains("..")) throw new ArgumentException("Not a package name.");
        if (Game.Running) throw new InvalidOperationException("Close the game first: DLC is read while it runs.");
        foreach (var dir in new[] { Paths.Dlc, Paths.DlcDisabled })
            foreach (var name in new[] { id, id + ".title", id + ".license", id + ".mod" })
            {
                var p = Path.Combine(dir, name);
                if (Directory.Exists(p)) Directory.Delete(p, true);
                else if (File.Exists(p)) File.Delete(p);
            }
        if (File.Exists(Path.Combine(AppContext.BaseDirectory, "mods", id)) || CareerMod.All.Any(m => m.Id == id))
            File.AppendAllText(Removed, id + Environment.NewLine);
    }
}
