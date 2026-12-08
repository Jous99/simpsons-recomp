// SimpsonsLauncher.exe: the launcher window. Build and play the port, choose the resolution, full screen and
// volume, and update to the latest release.
//
// C# 5 on the .NET Framework 4.8 that ships with Windows, compiled by the csc.exe that ships with it
// (launcher\build.cmd), so building it needs nothing installed. The pictures come from the user's own copy of
// the game (PS3_GAME\PIC1.PNG, PIC0.PNG and ICON0.PNG); without them it draws its own sky. Builds run the
// scripts (scripts\launcher.ps1 -Action ...) hidden, with their output in the log panel. Settings are kept in
// data\launcher.json.
using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.Globalization;
using System.IO;
using System.Net;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Web.Script.Serialization;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Shapes;
using System.Windows.Threading;

[assembly: System.Reflection.AssemblyTitle("simpsons-recomp launcher")]
[assembly: System.Reflection.AssemblyProduct("simpsons-recomp")]

namespace SimpsonsRecomp {

class Settings {
    public string Game = "game\\Simpsons Game, The";
    public string Resolution = "1280x720";
    public bool Fullscreen = false;
    public int Volume = 100;
    public bool Vulkan = true;
    public bool Console = false;
    public bool CheckUpdates = true;
    public int Jobs = 8;

    static T Get<T>(Dictionary<string, object> d, string key, T fallback) {
        object v;
        if (d == null || !d.TryGetValue(key, out v) || v == null) return fallback;
        try { return (T)Convert.ChangeType(v, typeof(T), CultureInfo.InvariantCulture); } catch { return fallback; }
    }

    public static Settings Load(string path) {
        var s = new Settings();
        try {
            if (!File.Exists(path)) return s;
            var d = new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(File.ReadAllText(path));
            s.Game = Get(d, "Game", s.Game);
            s.Resolution = Get(d, "Resolution", s.Resolution);
            s.Fullscreen = Get(d, "Fullscreen", s.Fullscreen);
            s.Volume = Get(d, "Volume", s.Volume);
            s.Vulkan = Get(d, "Vulkan", s.Vulkan);
            s.Console = Get(d, "Console", s.Console);
            s.CheckUpdates = Get(d, "CheckUpdates", s.CheckUpdates);
            s.Jobs = Get(d, "Jobs", s.Jobs);
        } catch { }
        return s;
    }

    public void Save(string path) {
        var d = new Dictionary<string, object>();
        d["Game"] = Game; d["Resolution"] = Resolution; d["Fullscreen"] = Fullscreen; d["Volume"] = Volume;
        d["Vulkan"] = Vulkan; d["Console"] = Console; d["CheckUpdates"] = CheckUpdates; d["Jobs"] = Jobs;
        try {
            Directory.CreateDirectory(System.IO.Path.GetDirectoryName(path));
            File.WriteAllText(path, new JavaScriptSerializer().Serialize(d));
        } catch { }
    }
}

// A child process whose output goes to the log panel and to a log file.
class Job {
    public Process Process;
    public string Title;
    public Action Then;
    public StreamWriter LogFile;
    public readonly ConcurrentQueue<string> Lines = new ConcurrentQueue<string>();
}

class Launcher {
    const string Repo = "Jous99/simpsons-recomp";

    readonly string root, dataDir, settingsPath, exe;
    readonly Settings cfg;
    Window window;
    readonly Dictionary<string, FrameworkElement> ui = new Dictionary<string, FrameworkElement>();
    Job job, game;
    bool stopping;  // the user pressed STOP
    string[] updateResult;  // { local, latest } once a check finds a newer release
    bool checking;          // an update check is running
    string desktop;

    T U<T>(string name) where T : class { return ui[name] as T; }

    Launcher(string root) {
        this.root = root;
        dataDir = System.IO.Path.Combine(root, "data");
        settingsPath = System.IO.Path.Combine(dataDir, "launcher.json");
        exe = System.IO.Path.Combine(root, "build\\Release\\simpsons.exe");
        cfg = Settings.Load(settingsPath);
    }

    string GamePath {
        get { return System.IO.Path.IsPathRooted(cfg.Game) ? cfg.Game : System.IO.Path.Combine(root, cfg.Game); }
    }

    static Brush BrushOf(string color) { return (Brush)new BrushConverter().ConvertFromString(color); }

    // --- Window ------------------------------------------------------------------------------------------
    void Build() {
        using (var s = typeof(Launcher).Assembly.GetManifestResourceStream("Launcher.xaml"))
            window = (Window)XamlReader.Load(s);
        foreach (var name in new[] { "Sky", "Backdrop", "Logo", "TitleText", "Icon", "Resolution", "Fullscreen", "Volume",
                                     "VolumeText", "Vulkan", "ShowConsole", "CheckUpdates", "Update", "VersionText", "GameFolder",
                                     "Browse", "GameState", "Play", "PlayText", "BuildPlay", "Build", "Recompile",
                                     "Setup", "Saves", "LogToggle", "LogPanel", "Log", "Busy", "Status" })
            ui[name] = (FrameworkElement)window.FindName(name);

        AddClouds();
        UpdatePictures();

        // Resolutions, with the screen's own one.
        var screen = System.Windows.Forms.Screen.PrimaryScreen.Bounds;
        desktop = screen.Width + "x" + screen.Height;
        var sizes = new List<string> { "1280x720", "1600x900", "1920x1080", "2560x1440", "3840x2160" };
        if (!sizes.Contains(desktop)) sizes.Add(desktop);
        var res = U<ComboBox>("Resolution");
        foreach (var s in sizes) {
            var item = new ComboBoxItem { Content = s == desktop ? s + " (your screen)" : s, Tag = s };
            res.Items.Add(item);
            if (s == cfg.Resolution) res.SelectedItem = item;
        }
        if (res.SelectedIndex < 0) res.SelectedIndex = 0;
        U<CheckBox>("Fullscreen").IsChecked = cfg.Fullscreen;
        U<Slider>("Volume").Value = Math.Max(0, Math.Min(100, cfg.Volume));
        UpdateVolumeText();
        U<CheckBox>("Vulkan").IsChecked = cfg.Vulkan;
        U<CheckBox>("ShowConsole").IsChecked = cfg.Console;
        U<CheckBox>("CheckUpdates").IsChecked = cfg.CheckUpdates;
        U<TextBox>("GameFolder").Text = cfg.Game;

        // Events.
        U<Button>("Play").Click += delegate { if (game != null) StopGame(); else StartGame(); };
        U<Button>("BuildPlay").Click += delegate { StartTask("Build", "Building", StartGame); };
        U<Button>("Build").Click += delegate { StartTask("Build", "Building", null); };
        U<Button>("Recompile").Click += delegate { StartTask("Recompile", "Recompiling the EBOOT", null); };
        U<Button>("Setup").Click += delegate {
            if (MessageBox.Show(window, "This builds the tools, recompiles your EBOOT.elf and builds the game. It takes several minutes.\n\nGo ahead?",
                                "First-time setup", MessageBoxButton.OKCancel, MessageBoxImage.Question) == MessageBoxResult.OK)
                StartTask("Setup", "Setting up", null);
        };
        U<Button>("Saves").Click += delegate {
            var saves = System.IO.Path.Combine(dataDir, "dev_hdd0\\home\\00000001\\savedata");
            Directory.CreateDirectory(saves);
            Process.Start("explorer.exe", "\"" + saves + "\"");
        };
        // Without a known update the button checks now; once there is one, it installs it.
        U<Button>("Update").Click += delegate { if (updateResult != null) StartUpdate(); else StartUpdateCheck(true); };
        U<CheckBox>("CheckUpdates").Click += delegate { ReadControls(); if (cfg.CheckUpdates) StartUpdateCheck(false); };
        U<Button>("LogToggle").Click += delegate {
            var p = ui["LogPanel"];
            p.Visibility = p.Visibility == Visibility.Visible ? Visibility.Collapsed : Visibility.Visible;
        };
        U<Button>("Browse").Click += delegate {
            using (var dlg = new System.Windows.Forms.FolderBrowserDialog()) {
                dlg.Description = "The folder that holds PS3_GAME";
                dlg.SelectedPath = GamePath;
                if (dlg.ShowDialog() == System.Windows.Forms.DialogResult.OK) {
                    U<TextBox>("GameFolder").Text = dlg.SelectedPath;
                    ReadControls(); UpdatePictures(); UpdateButtons();
                }
            }
        };
        U<TextBox>("GameFolder").LostFocus += delegate { ReadControls(); UpdatePictures(); UpdateButtons(); };
        foreach (var c in new[] { "Fullscreen", "Vulkan", "ShowConsole" }) U<CheckBox>(c).Click += delegate { ReadControls(); };
        res.SelectionChanged += delegate { ReadControls(); };
        U<Slider>("Volume").ValueChanged += delegate { UpdateVolumeText(); };
        U<Slider>("Volume").LostMouseCapture += delegate { ReadControls(); };
        window.Closing += delegate {
            ReadControls();
            if (job != null) KillTree(job.Process);
        };

        var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(250) };
        timer.Tick += delegate { Tick(); };
        timer.Start();

        ShowVersion();
        UpdateButtons();
        SetStatus("Welcome to Springfield!");
    }

    BitmapImage Picture(string file) {
        var path = System.IO.Path.Combine(GamePath, "PS3_GAME\\" + file);
        if (!File.Exists(path)) return null;
        try {
            var bmp = new BitmapImage();
            bmp.BeginInit();
            bmp.CacheOption = BitmapCacheOption.OnLoad;  // do not keep the file open
            bmp.UriSource = new Uri(path);
            bmp.EndInit();
            return bmp;
        } catch { return null; }
    }

    void AddClouds() {
        var rand = new Random(7);
        var sky = U<Canvas>("Sky");
        int[][] clouds = { new[] { 80, 330 }, new[] { 380, 280 }, new[] { 620, 380 }, new[] { 860, 250 }, new[] { 230, 450 }, new[] { 980, 420 } };
        int[][] puffs = { new[] { 0, 20, 70, 44 }, new[] { 40, 0, 80, 64 }, new[] { 95, 14, 70, 50 }, new[] { 30, 28, 110, 40 } };
        foreach (var c in clouds) {
            double scale = 0.7 + rand.NextDouble() * 0.6;
            foreach (var p in puffs) {
                var e = new Ellipse { Width = p[2] * scale, Height = p[3] * scale, Fill = Brushes.White };
                Canvas.SetLeft(e, c[0] + p[0] * scale);
                Canvas.SetTop(e, c[1] + p[1] * scale);
                sky.Children.Add(e);
            }
        }
    }

    void UpdatePictures() {
        U<Image>("Backdrop").Source = Picture("PIC1.PNG");
        var logo = Picture("PIC0.PNG");
        if (logo != null && logo.PixelWidth >= 1000 && logo.PixelHeight >= 560) {
            // PIC0 is 1000x560 with the logo in its lower middle.
            U<Image>("Logo").Source = new CroppedBitmap(logo, new Int32Rect(215, 285, 580, 275));
            ui["TitleText"].Visibility = Visibility.Collapsed;
        } else {
            U<Image>("Logo").Source = null;
            ui["TitleText"].Visibility = Visibility.Visible;
        }
        var icon = Picture("ICON0.PNG");
        U<Image>("Icon").Source = icon;
        if (icon != null) window.Icon = icon;
    }

    void UpdateVolumeText() {
        int v = (int)U<Slider>("Volume").Value;
        U<TextBlock>("VolumeText").Text = v == 0 ? "Mute" : v + " %";
    }

    void ReadControls() {
        var item = U<ComboBox>("Resolution").SelectedItem as ComboBoxItem;
        if (item != null) cfg.Resolution = (string)item.Tag;
        cfg.Fullscreen = U<CheckBox>("Fullscreen").IsChecked == true;
        cfg.Volume = (int)U<Slider>("Volume").Value;
        cfg.Vulkan = U<CheckBox>("Vulkan").IsChecked == true;
        cfg.Console = U<CheckBox>("ShowConsole").IsChecked == true;
        cfg.CheckUpdates = U<CheckBox>("CheckUpdates").IsChecked == true;
        cfg.Game = U<TextBox>("GameFolder").Text.Trim();
        cfg.Save(settingsPath);
    }

    bool HasExe { get { return File.Exists(exe); } }

    // The game records the SPU code it runs in data\spu_cache\records.bin; a build compiles it in. Newer than the
    // game executable: there is recorded code the build has not compiled yet.
    bool NewSpuCode {
        get {
            var records = System.IO.Path.Combine(dataDir, "spu_cache\\records.bin");
            try {
                return File.Exists(records) && new FileInfo(records).Length > 0 &&
                       File.GetLastWriteTimeUtc(records) > File.GetLastWriteTimeUtc(exe);
            } catch { return false; }
        }
    }

    bool UpdateGameState() {
        string g = GamePath, msg, color;
        bool hasGame = Directory.Exists(System.IO.Path.Combine(g, "PS3_GAME"));
        bool hasElf = File.Exists(System.IO.Path.Combine(g, "PS3_GAME\\USRDIR\\EBOOT.elf"));
        bool hasGen = File.Exists(System.IO.Path.Combine(root, "generated\\function_table.cpp"));
        if (!hasGame) { msg = "No PS3_GAME folder there."; color = "#C62828"; }
        else if (!hasElf) { msg = "PS3_GAME found, but no decrypted USRDIR\\EBOOT.elf (see the README)."; color = "#C62828"; }
        else if (!hasGen) { msg = "Game found. Not recompiled yet: click First-time setup."; color = "#E65100"; }
        else if (!HasExe) { msg = "Recompiled, not built yet: click Build."; color = "#E65100"; }
        else if (NewSpuCode) { msg = "Ready to play. New SPU code was recorded: Build compiles it in (faster)."; color = "#2E7D32"; }
        else { msg = "Ready to play."; color = "#2E7D32"; }
        U<TextBlock>("GameState").Text = msg;
        U<TextBlock>("GameState").Foreground = BrushOf(color);
        return hasGame;
    }

    void SetStatus(string text) { U<TextBlock>("Status").Text = text; }

    void AddLog(string text) {
        if (string.IsNullOrEmpty(text)) return;
        var log = U<TextBox>("Log");
        log.AppendText(text);
        if (log.Text.Length > 400000) log.Text = log.Text.Substring(log.Text.Length - 300000);
        log.ScrollToEnd();
    }

    void UpdateButtons() {
        bool busy = job != null, running = game != null;
        bool hasGame = UpdateGameState();
        foreach (var b in new[] { "BuildPlay", "Build", "Recompile", "Setup" }) ui[b].IsEnabled = !busy && !running;
        ui["Play"].IsEnabled = !busy && (running || (HasExe && hasGame));
        U<TextBlock>("PlayText").Text = running ? "STOP" : "PLAY!";
        U<Button>("Play").Background = BrushOf(running ? "#F26A2E" : "#FFD90F");
        ui["Busy"].Visibility = busy ? Visibility.Visible : Visibility.Hidden;
        ui["Browse"].IsEnabled = !busy;
        ui["Update"].IsEnabled = !busy && !running && !checking;
        ui["GameFolder"].IsEnabled = !busy;
    }

    // --- Child processes -----------------------------------------------------------------------------------
    Job Run(string file, string args, string logPath, bool capture, Encoding encoding) {
        var psi = new ProcessStartInfo(file, args) { UseShellExecute = false, WorkingDirectory = root };
        var j = new Job();
        if (capture) {
            psi.CreateNoWindow = true;
            psi.RedirectStandardOutput = true;
            psi.RedirectStandardError = true;
            psi.StandardOutputEncoding = encoding;
            psi.StandardErrorEncoding = encoding;
            Directory.CreateDirectory(dataDir);
            j.LogFile = new StreamWriter(logPath, false, new UTF8Encoding(false)) { AutoFlush = true };
        }
        j.Process = new Process { StartInfo = psi, EnableRaisingEvents = true };
        if (capture) {
            DataReceivedEventHandler h = (s, e) => {
                if (e.Data == null) return;
                j.Lines.Enqueue(e.Data);
                lock (j) { try { j.LogFile.WriteLine(e.Data); } catch { } }
            };
            j.Process.OutputDataReceived += h;
            j.Process.ErrorDataReceived += h;
        }
        j.Process.Start();
        if (capture) { j.Process.BeginOutputReadLine(); j.Process.BeginErrorReadLine(); }
        return j;
    }

    static void Drain(Job j, StringBuilder into) {
        string line;
        while (j.Lines.TryDequeue(out line)) into.Append(line).Append("\r\n");
    }

    static void KillTree(Process p) {
        try {
            if (p.HasExited) return;
            var psi = new ProcessStartInfo("taskkill.exe", "/F /T /PID " + p.Id) { UseShellExecute = false, CreateNoWindow = true };
            Process.Start(psi).WaitForExit(5000);
        } catch { }
    }

    void StartTask(string action, string title, Action then) {
        ReadControls();
        string script = System.IO.Path.Combine(root, "scripts\\launcher.ps1");
        string args = "-NoProfile -ExecutionPolicy Bypass -File \"" + script + "\" -Action " + action +
                      " -Game \"" + GamePath + "\" -Jobs " + cfg.Jobs;
        U<TextBox>("Log").Clear();
        ui["LogPanel"].Visibility = Visibility.Visible;
        AddLog("> " + title + "\r\n");
        var oem = Encoding.GetEncoding(CultureInfo.CurrentCulture.TextInfo.OEMCodePage);
        try {
            job = Run("powershell.exe", args, System.IO.Path.Combine(dataDir, "launcher-" + action.ToLowerInvariant() + ".log"), true, oem);
        } catch (Exception e) {
            AddLog("Could not start PowerShell: " + e.Message + "\r\n");
            return;
        }
        job.Title = title;
        job.Then = then;
        SetStatus("Mmm... " + title.ToLowerInvariant() + "...");
        UpdateButtons();
    }

    static string Quote(string s) { return "\"" + s + "\""; }

    void StartGame() {
        ReadControls();
        UpdateGameState();
        if (!HasExe) { SetStatus("D'oh! The game is not built yet."); return; }
        var args = new List<string> { Quote(GamePath), "--resolution", cfg.Resolution };
        if (cfg.Fullscreen) args.Add("--fullscreen");
        if (!cfg.Vulkan) args.Add("--no-vulkan");
        if (cfg.Volume <= 0) args.Add("--no-audio");
        else if (cfg.Volume < 100) { args.Add("--volume"); args.Add(cfg.Volume.ToString(CultureInfo.InvariantCulture)); }
        try {
            if (!cfg.Console) U<TextBox>("Log").Clear();
            game = Run(exe, string.Join(" ", args), System.IO.Path.Combine(dataDir, "last-run.log"), !cfg.Console, Encoding.UTF8);
        } catch (Exception e) {
            SetStatus("D'oh! The game did not start: " + e.Message);
            return;
        }
        SetStatus("Woo-hoo! Playing at " + cfg.Resolution + " in " + (cfg.Fullscreen ? "full screen" : "a window") + ".");
        UpdateButtons();
    }

    void StopGame() { if (game != null) { stopping = true; KillTree(game.Process); } }

    void Tick() {
        var text = new StringBuilder();
        if (job != null) {
            Drain(job, text);
            if (job.Process.HasExited) {
                job.Process.WaitForExit();  // flushes the output events
                Drain(job, text);
                AddLog(text.ToString()); text.Clear();
                bool ok = job.Process.ExitCode == 0;
                var then = job.Then;
                var title = job.Title;
                if (job.LogFile != null) job.LogFile.Dispose();
                job = null;
                if (ok) {
                    SetStatus("Woo-hoo! " + title + " finished.");
                    UpdateButtons();
                    if (then != null) then();
                } else {
                    SetStatus("D'oh! " + title + " failed: see the log.");
                    ui["LogPanel"].Visibility = Visibility.Visible;
                    UpdateButtons();
                }
            }
        }
        if (game != null) {
            Drain(game, text);
            if (game.Process.HasExited) {
                game.Process.WaitForExit();
                Drain(game, text);
                int code = game.Process.ExitCode;
                if (game.LogFile != null) game.LogFile.Dispose();
                game = null;
                bool stopped = stopping;
                stopping = false;
                if (stopped) SetStatus("Game stopped.");
                else if (code == 0) SetStatus("The game has closed. Excellent...");
                else { SetStatus("D'oh! The game stopped (code " + code + "): see the log."); ui["LogPanel"].Visibility = Visibility.Visible; }
                UpdateGameState();  // it may have recorded new SPU code
                UpdateButtons();
            }
        }
        AddLog(text.ToString());
    }

    // --- Updates ---------------------------------------------------------------------------------------------
    static Version ParseVersion(string tag) {
        var m = Regex.Match(tag ?? "", @"^v?(\d+)\.(\d+)(?:\.(\d+))?");
        if (!m.Success) return null;
        return new Version(int.Parse(m.Groups[1].Value), int.Parse(m.Groups[2].Value),
                           m.Groups[3].Success ? int.Parse(m.Groups[3].Value) : 0);
    }

    // The newest release tag this copy contains (the same rules as scripts\update.ps1).
    string LocalVersion() {
        if (Directory.Exists(System.IO.Path.Combine(root, ".git"))) {
            try {
                var psi = new ProcessStartInfo("git", "-C " + Quote(root) + " describe --tags --abbrev=0 --match v[0-9]*") {
                    UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
                using (var p = Process.Start(psi)) {
                    string o = p.StandardOutput.ReadToEnd().Trim();
                    p.WaitForExit();
                    return p.ExitCode == 0 ? o : "";
                }
            } catch { return ""; }  // no git: treated like a copy of unknown version
        }
        var file = System.IO.Path.Combine(root, "VERSION");
        if (File.Exists(file)) {
            var v = File.ReadAllText(file).Trim();
            if (v.Length > 0 && !v.StartsWith("$Format")) return v;
        }
        var installed = System.IO.Path.Combine(dataDir, "update\\installed.txt");
        return File.Exists(installed) ? File.ReadAllText(installed).Trim() : "";
    }

    // What the version label shows: the release tag, and in a git clone how many commits it is past that tag.
    string DisplayVersion() {
        if (Directory.Exists(System.IO.Path.Combine(root, ".git"))) {
            try {
                var psi = new ProcessStartInfo("git", "-C " + Quote(root) + " describe --tags --match v[0-9]*") {
                    UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true };
                using (var p = Process.Start(psi)) {
                    string o = p.StandardOutput.ReadToEnd().Trim();
                    p.WaitForExit();
                    var m = Regex.Match(o, @"^(v[\d.]+)-(\d+)-g[0-9a-f]+$");
                    if (m.Success) return m.Groups[1].Value + " +" + m.Groups[2].Value + " (git)";
                    if (p.ExitCode == 0 && o.Length > 0) return o;
                }
            } catch { }
            return "git";
        }
        var v = LocalVersion();
        return v.Length > 0 ? v : "unknown version";
    }

    void ShowVersion() {
        new Thread(() => {
            string v = DisplayVersion();
            window.Dispatcher.BeginInvoke(new Action(() => U<TextBlock>("VersionText").Text = v));
        }) { IsBackground = true }.Start();
    }

    // Asks GitHub for the latest release. `manual`: the user clicked the button, so say what came of it.
    void StartUpdateCheck(bool manual) {
        if (checking || updateResult != null) return;
        checking = true;
        if (manual) { U<Button>("Update").Content = "Checking..."; SetStatus("Checking for updates..."); }
        UpdateButtons();
        var t = new Thread(() => {
            string[] found = null;
            string message;
            try {
                ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12;
                var req = (HttpWebRequest)WebRequest.Create("https://api.github.com/repos/" + Repo + "/releases/latest");
                req.UserAgent = "simpsons-recomp-launcher";
                req.Accept = "application/vnd.github+json";
                req.Timeout = 15000;
                string body;
                using (var resp = req.GetResponse())
                using (var rd = new StreamReader(resp.GetResponseStream())) body = rd.ReadToEnd();
                var d = new JavaScriptSerializer().Deserialize<Dictionary<string, object>>(body);
                string latest = d["tag_name"] as string;
                string local = LocalVersion();
                Version lv = ParseVersion(local), rv = ParseVersion(latest);
                if (rv != null && (lv == null || rv > lv)) {
                    found = new[] { local, latest };
                    message = "Ay caramba! Version " + latest + " is out: click Update.";
                } else {
                    message = "You have the latest version (" + latest + ").";
                }
            } catch (Exception e) {
                message = "Could not check for updates: " + e.Message;
            }
            window.Dispatcher.BeginInvoke(new Action(() => {
                checking = false;
                var button = U<Button>("Update");
                if (found != null) {
                    updateResult = found;
                    button.Content = "Update to " + found[1];
                    button.Background = BrushOf("#F26A2E");
                } else {
                    button.Content = "Check for updates";
                }
                // A check at start speaks only when there is something new; a click always answers.
                if ((manual || found != null) && job == null && game == null) SetStatus(message);
                if (found == null && !manual && message.StartsWith("Could not")) AddLog(message + "\r\n");
                UpdateButtons();
            }));
        }) { IsBackground = true };
        t.Start();
    }

    void StartUpdate() {
        var r = updateResult;
        if (r == null) return;
        string from = r[0].Length > 0 ? r[0] : "this version";
        if (MessageBox.Show(window, "Update from " + from + " to " + r[1] + "?\n\nYour game files, saves and settings are kept. " +
                            "The tools and the game are rebuilt afterwards, which takes several minutes. The launcher opens again when it is done.",
                            "Update", MessageBoxButton.OKCancel, MessageBoxImage.Question) != MessageBoxResult.OK)
            return;
        StartTask("Update", "Updating", () => {
            // The rebuild put the new launcher in place (launcher\build.cmd): open it.
            try { Process.Start(new ProcessStartInfo(System.IO.Path.Combine(root, "SimpsonsLauncher.exe")) { WorkingDirectory = root }); } catch { }
            window.Close();
        });
    }

    // --- Start ---------------------------------------------------------------------------------------------------
    // The repository: the folder of the exe, or the nearest parent holding scripts\launcher.ps1.
    static string FindRoot() {
        var dir = AppDomain.CurrentDomain.BaseDirectory;
        while (!string.IsNullOrEmpty(dir)) {
            if (File.Exists(System.IO.Path.Combine(dir, "scripts\\launcher.ps1"))) return dir.TrimEnd('\\');
            dir = System.IO.Path.GetDirectoryName(dir.TrimEnd('\\'));
        }
        return null;
    }

    void SaveSnapshot(string path) {
        var content = (FrameworkElement)window.Content;
        var bmp = new RenderTargetBitmap((int)content.ActualWidth, (int)content.ActualHeight, 96, 96, PixelFormats.Pbgra32);
        bmp.Render(content);
        var png = new PngBitmapEncoder();
        png.Frames.Add(BitmapFrame.Create(bmp));
        using (var fs = File.Create(path)) png.Save(fs);
    }

    [STAThread]
    static int Main() {
        var root = FindRoot();
        if (root == null) {
            MessageBox.Show("SimpsonsLauncher.exe has to be in the simpsons-recomp folder (the one with scripts\\launcher.ps1).",
                            "simpsons-recomp", MessageBoxButton.OK, MessageBoxImage.Error);
            return 1;
        }
        // A rebuild replaces this exe while it runs by renaming it: remove what an earlier one left.
        try { File.Delete(System.IO.Path.Combine(root, "SimpsonsLauncher.exe.old")); } catch { }

        var app = new Application { ShutdownMode = ShutdownMode.OnMainWindowClose };
        var l = new Launcher(root);
        l.Build();
        string snapshot = Environment.GetEnvironmentVariable("SIMPSONS_LAUNCHER_SNAPSHOT");
        if (!string.IsNullOrEmpty(snapshot)) {
            // For checking the layout: save the window's picture as a PNG and close.
            l.window.ContentRendered += delegate { l.SaveSnapshot(snapshot); l.window.Close(); };
        } else if (l.cfg.CheckUpdates) {
            l.StartUpdateCheck(false);
        }
        return app.Run(l.window);
    }
}

}  // namespace SimpsonsRecomp
