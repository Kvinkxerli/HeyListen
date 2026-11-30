// Copyright (C) 2026 Sacrappy
// Additional terms under GNU GPL v3 section 7(b): see ADDITIONAL-TERMS.md

using System.Diagnostics;
using System.IO;
using System.Text;
using System.Text.Json;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace HookshotBuilder;

/// The mod manager's command line, as the build tools ship it (tools\modmgr\mods.py; builder\py\hookshot_builder\mods.py in the source tree).
/// One implementation for both launchers and the tests: this class only starts it and reads the one JSON object it prints.
sealed class ModsCli
{
    readonly Tools tools;
    readonly string game;
    public ModsCli(Tools tools, string game) { this.tools = tools; this.game = game; }

    string? Script
    {
        get
        {
            foreach (var p in new[] { Path.Combine(tools.Root, "modmgr", "mods.py"), Path.Combine(tools.Root, "builder", "py", "hookshot_builder", "mods.py") })
                if (File.Exists(p)) return p;
            return null;
        }
    }

    public static JsonElement Fail(string message) =>
        JsonDocument.Parse("{\"ok\":false,\"error\":" + JsonSerializer.Serialize(message) + "}").RootElement.Clone();

    public Task<JsonElement> Run(params string[] args) => RunWith(null, default, args);

    /// progress gets (bytes done, bytes total) from the "progress n total" lines the install writes on stderr; cancelling kills the process
    /// (a half download is removed by the next call), and nothing is installed
    public async Task<JsonElement> RunWith(Action<long, long>? progress, CancellationToken ct, params string[] args)
    {
        var script = Script;
        if (script == null) return Fail("The mod manager's core (mods.py) is not in the build tools.");
        var si = new ProcessStartInfo(tools.Python)
        {
            WorkingDirectory = tools.Root, UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true,
            RedirectStandardError = true, StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8,
        };
        foreach (var a in tools.PythonArgs ?? Array.Empty<string>()) si.ArgumentList.Add(a);
        foreach (var a in new[] { "-X", "utf8", "-I", "-B", script }) si.ArgumentList.Add(a);
        foreach (var a in args) si.ArgumentList.Add(a);
        si.ArgumentList.Add("--game");
        si.ArgumentList.Add(game);
        try
        {
            using var p = Process.Start(si)!;
            var err = Task.Run(async () =>
            {
                string? line;
                while ((line = await p.StandardError.ReadLineAsync()) != null)
                {
                    var f = line.Split(' ');
                    if (progress != null && f.Length == 3 && f[0] == "progress" && long.TryParse(f[1], out var n) && long.TryParse(f[2], out var t)) progress(n, t);
                }
            });
            using var reg = ct.Register(() => { try { p.Kill(true); } catch (Exception) { } });
            var text = await p.StandardOutput.ReadToEndAsync();
            await p.WaitForExitAsync();
            await err;
            if (ct.IsCancellationRequested) return Fail("cancelled: nothing was installed");
            try
            {
                using var doc = JsonDocument.Parse(text);
                return doc.RootElement.Clone();
            }
            catch (JsonException) { return Fail("The mod manager gave an answer that cannot be read."); }
        }
        catch (Exception e) { return Fail("The mod manager could not run: " + e.Message); }
    }

    // (reading an answer: every key with a default)
    public static string Str(JsonElement e, string k, string d = "") =>
        e.ValueKind == JsonValueKind.Object && e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.String ? v.GetString() ?? d : d;
    public static long Num(JsonElement e, string k, long d = 0) =>
        e.ValueKind == JsonValueKind.Object && e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.Number && v.TryGetInt64(out var n) ? n : d;
    public static bool Bool(JsonElement e, string k, bool d = false) =>
        e.ValueKind == JsonValueKind.Object && e.TryGetProperty(k, out var v) && (v.ValueKind == JsonValueKind.True || v.ValueKind == JsonValueKind.False) ? v.GetBoolean() : d;
    public static IEnumerable<JsonElement> List(JsonElement e, string k) =>
        e.ValueKind == JsonValueKind.Object && e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.Array ? v.EnumerateArray().ToList() : new List<JsonElement>();
    public static JsonElement Obj(JsonElement e, string k) =>
        e.ValueKind == JsonValueKind.Object && e.TryGetProperty(k, out var v) && v.ValueKind == JsonValueKind.Object ? v : default;
    public static bool Ok(JsonElement e) => Bool(e, "ok");
}

/// The Mods page of the Windows launcher, as a window: the installed mods as rows (a switch, up and down for the order, read me, remove),
/// a banner when a rebuild is needed with the button that starts it, conflicts on the rows, "Install from a file...", and a "Browse
/// GameBanana" tab (search, sort, category, rows, details with the files, Install with progress and cancel). It calls the manager's command
/// line (ModsCli) and parses its JSON. Written without a compiler on hand: compile it before trusting it.
sealed class ModsWindow : Window
{
    const string GbNotice =
        "These mods are other people's works, hosted by GameBanana and shared under their authors' own licences. HeyListen only lists them and, " +
        "when you press Install, downloads that one file from GameBanana and unpacks it into your mods folder. GameBanana sees your IP address, " +
        "as any website does when you visit it. Nothing else about you is sent.";
    const string RebuildAbout =
        "The whole game is translated to PC code again, then only the changed parts are compiled: about 15 minutes on a fast PC (measured: 9 minutes " +
        "of translation, 6 of compiling), more on a slower one. Taking a code mod out later costs the same.";
    static readonly (string Label, string Alias)[] Sorts =
    {
        ("Newest", "Generic_Newest"), ("Recently updated", "Generic_LatestUpdated"), ("Most liked", "Generic_MostLiked"),
        ("Most downloaded", "Generic_MostDownloaded"), ("Most viewed", "Generic_MostViewed"), ("Name A-Z", "Generic_Alphabetically"),
    };

    readonly ModsCli cli;
    readonly string folder;
    readonly Brush ink, soft, warn, bad, good, panel;
    readonly StackPanel installedRows = new();
    readonly StackPanel gbRows = new();
    readonly Border banner = new() { Visibility = Visibility.Collapsed, Padding = new Thickness(10), Margin = new Thickness(0, 0, 0, 8) };
    readonly TextBlock bannerText = new() { TextWrapping = TextWrapping.Wrap };
    readonly TextBlock status = new() { TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, 8, 0, 0) };
    readonly TabControl tabs = new();
    readonly TabItem browseTab = new() { Header = "Browse GameBanana" };
    readonly TextBox search = new() { Width = 200, Margin = new Thickness(0, 0, 8, 0) };
    readonly ComboBox sort = new() { Width = 150, Margin = new Thickness(0, 0, 8, 0) };
    readonly ComboBox category = new() { Width = 170, Margin = new Thickness(0, 0, 8, 0) };
    readonly TextBlock pageLabel = new() { VerticalAlignment = VerticalAlignment.Center, Margin = new Thickness(10, 0, 10, 0) };
    readonly Dictionary<string, long> categories = new();
    JsonElement data;
    int gbPage = 1, gbPages = 1;
    bool browseLoaded;
    string rebuildCodeMods = "off";
    CancellationTokenSource gbCts = new();   // (the download in progress: Cancel and closing the details window stop it)

    /// What the player chose: null (closed), or rebuild the game now with the code mods option on or off
    public (bool On, bool Rebuild)? Result;

    ModsWindow(Window owner, Tools tools, string folder)
    {
        this.folder = folder;
        cli = new ModsCli(tools, folder);
        Brush Res(string key, Brush fallback) => owner.TryFindResource(key) as Brush ?? fallback;
        ink = Res("Ink", Brushes.White);
        soft = Res("InkSoft", Brushes.LightGray);
        warn = Res("Warn", Brushes.Orange);
        bad = Brushes.IndianRed;
        good = Brushes.LightGreen;
        panel = new SolidColorBrush(Color.FromArgb(40, 255, 255, 255));
        Title = "Mods";
        Owner = owner;
        WindowStartupLocation = WindowStartupLocation.CenterOwner;
        Width = 820;
        Height = 700;
        Background = Res("Page", Brushes.Black);
        Foreground = ink;
        var root = new Grid { Margin = new Thickness(20) };
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.RowDefinitions.Add(new RowDefinition { Height = new GridLength(1, GridUnitType.Star) });
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.RowDefinitions.Add(new RowDefinition { Height = GridLength.Auto });
        root.Children.Add(Text("Mods", 22, ink, FontWeights.Bold));
        tabs.Items.Add(new TabItem { Header = "Installed", Content = BuildInstalled() });
        browseTab.Content = BuildBrowse();
        tabs.Items.Add(browseTab);
        tabs.SelectionChanged += (_, e) =>
        {
            if (ReferenceEquals(e.OriginalSource, tabs) && ReferenceEquals(tabs.SelectedItem, browseTab) && !browseLoaded) { browseLoaded = true; _ = LoadCategories(); _ = LoadPage(1); }
        };
        Grid.SetRow(tabs, 1);
        tabs.Margin = new Thickness(0, 10, 0, 0);
        root.Children.Add(tabs);
        Grid.SetRow(status, 2);
        status.Foreground = warn;
        root.Children.Add(status);
        var close = new Button { Content = "Close", Padding = new Thickness(18, 6, 18, 6), HorizontalAlignment = HorizontalAlignment.Right, Margin = new Thickness(0, 10, 0, 0) };
        close.Click += (_, _) => Close();
        Grid.SetRow(close, 3);
        root.Children.Add(close);
        Content = root;
        Loaded += async (_, _) => await RefreshInstalled();
    }

    /// The window, modal. Returns what the player chose (see Result)
    public static (bool On, bool Rebuild)? Show(Window owner, Tools tools, string folder)
    {
        var w = new ModsWindow(owner, tools, folder);
        w.ShowDialog();
        return w.Result;
    }

    TextBlock Text(string s, double size = 13, Brush? b = null, FontWeight? weight = null, double top = 0) => new()
    {
        Text = s, Foreground = b ?? soft, FontSize = size, TextWrapping = TextWrapping.Wrap, Margin = new Thickness(0, top, 0, 0), FontWeight = weight ?? FontWeights.Normal,
    };

    static string Size(long n) => n >= 1L << 30 ? $"{n / (double)(1L << 30):F1} GB" : n >= 1L << 20 ? $"{n / (double)(1L << 20):F1} MB" : n >= 1L << 10 ? $"{n / 1024.0:F1} KB" : $"{n} B";
    static string Date(long ts) => ts > 0 ? DateTimeOffset.FromUnixTimeSeconds(ts).ToString("yyyy-MM-dd") : "?";

    Button Small(string text, RoutedEventHandler click, bool enabled = true)
    {
        var b = new Button { Content = text, Padding = new Thickness(8, 2, 8, 2), Margin = new Thickness(3, 0, 0, 0), IsEnabled = enabled };
        b.Click += click;
        return b;
    }

    // ---- the installed mods ----
    UIElement BuildInstalled()
    {
        var dock = new DockPanel { Margin = new Thickness(0, 10, 0, 0) };
        var foot = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 8, 0, 0) };
        foot.Children.Add(Small("Install from a file...", async (_, _) => await InstallFromFile()));
        foot.Children.Add(Small("Open the mods folder", (_, _) => Process.Start(new ProcessStartInfo(System.IO.Path.Combine(folder, "mods")) { UseShellExecute = true })));
        foot.Children.Add(Text("  The mod lower in the list wins when two have the same file.", 12));
        DockPanel.SetDock(foot, Dock.Bottom);
        dock.Children.Add(foot);
        var bannerGrid = new DockPanel();
        var rebuild = new Button { Content = "Rebuild the game now", Padding = new Thickness(12, 4, 12, 4), VerticalAlignment = VerticalAlignment.Center };
        rebuild.Click += (_, _) => Rebuild();
        DockPanel.SetDock(rebuild, Dock.Right);
        bannerGrid.Children.Add(rebuild);
        bannerText.Foreground = warn;
        bannerGrid.Children.Add(bannerText);
        banner.Child = bannerGrid;
        banner.Background = panel;
        DockPanel.SetDock(banner, Dock.Top);
        dock.Children.Add(banner);
        dock.Children.Add(new ScrollViewer { Content = installedRows, VerticalScrollBarVisibility = ScrollBarVisibility.Auto });
        return dock;
    }

    async Task RefreshInstalled()
    {
        var d = await cli.Run("list");
        if (!ModsCli.Ok(d)) { status.Text = ModsCli.Str(d, "error", "The mods could not be listed."); return; }
        data = d;
        DrawInstalled();
    }

    void DrawInstalled()
    {
        installedRows.Children.Clear();
        var rb = ModsCli.Obj(data, "rebuild");
        if (ModsCli.Bool(data, "needs_rebuild"))
        {
            rebuildCodeMods = ModsCli.Str(rb, "code_mods", "off");
            var why = ModsCli.Str(rb, "reason", "the code mods changed");
            bannerText.Text = $"A rebuild is needed: {why}. {RebuildAbout}";
            banner.Visibility = Visibility.Visible;
        }
        else banner.Visibility = Visibility.Collapsed;
        var mods = ModsCli.List(data, "mods").ToList();
        if (mods.Count == 0) installedRows.Children.Add(Text("No mod is installed. Use Install from a file..., or browse GameBanana.", 13, soft, null, 8));
        foreach (var m in mods)
        {
            var name = ModsCli.Str(m, "name");
            var card = new Border { Background = panel, Padding = new Thickness(8), Margin = new Thickness(0, 0, 0, 6), CornerRadius = new CornerRadius(4) };
            var stack = new StackPanel();
            var row = new DockPanel();
            var sw = new CheckBox { Content = name, IsChecked = ModsCli.Bool(m, "enabled"), IsEnabled = !ModsCli.Bool(m, "locked"), Foreground = ink, VerticalAlignment = VerticalAlignment.Center };
            sw.Click += async (_, _) => await Toggle(name, sw.IsChecked == true);
            var buttons = new StackPanel { Orientation = Orientation.Horizontal };
            DockPanel.SetDock(buttons, Dock.Right);
            buttons.Children.Add(Small("Up", async (_, _) => await Move(name, "up")));
            buttons.Children.Add(Small("Down", async (_, _) => await Move(name, "down")));
            if (ModsCli.Str(m, "readme").Length > 0) buttons.Children.Add(Small("Read me", async (_, _) => await ShowReadme(name)));
            var origin = ModsCli.Obj(m, "origin");
            var page = ModsCli.Str(origin, "page_url");
            if (page.StartsWith("https://gamebanana.com/", StringComparison.Ordinal))
                buttons.Children.Add(Small("GameBanana page", (_, _) => Process.Start(new ProcessStartInfo(page) { UseShellExecute = true })));
            buttons.Children.Add(Small("Remove", async (_, _) => await Remove(name)));
            row.Children.Add(buttons);
            var kind = ModsCli.Str(m, "kind") switch { "exefs" => "code (exeFS)", "both" => "RomFS + code", _ => "RomFS" };
            var manifest = ModsCli.Obj(m, "manifest");
            var meta = new List<string> { kind };
            var version = ModsCli.Str(manifest, "version", ModsCli.Str(origin, "version"));
            var author = ModsCli.Str(manifest, "author", ModsCli.Str(origin, "author"));
            if (version.Length > 0) meta.Add("v" + version);
            if (author.Length > 0) meta.Add("by " + author);
            meta.Add(Size(ModsCli.Num(m, "size")));
            var left = new StackPanel { Orientation = Orientation.Horizontal };
            left.Children.Add(sw);
            left.Children.Add(Text("   " + string.Join(" · ", meta), 12));
            row.Children.Add(left);
            stack.Children.Add(row);
            foreach (var c in ModsCli.List(m, "conflicts")) stack.Children.Add(Text("Conflict: " + c.GetString(), 12, bad, null, 2));
            foreach (var w in ModsCli.List(m, "warnings")) stack.Children.Add(Text(w.GetString() ?? "", 12, warn, null, 2));
            card.Child = stack;
            installedRows.Children.Add(card);
        }
    }

    async Task Toggle(string name, bool on)
    {
        var r = await cli.Run(on ? "enable" : "disable", name);
        status.Text = ModsCli.Ok(r) ? "" : ModsCli.Str(r, "error");
        await RefreshInstalled();
    }

    async Task Move(string name, string dir)
    {
        var r = await cli.Run("move", name, dir);
        if (!ModsCli.Ok(r)) status.Text = ModsCli.Str(r, "error");
        await RefreshInstalled();
    }

    async Task Remove(string name)
    {
        if (MessageBox.Show(this, $"Remove {name}?\n\nIt is moved to mods\\.removed in your game folder, not deleted.", "HeyListen", MessageBoxButton.YesNo) != MessageBoxResult.Yes) return;
        var r = await cli.Run("remove", name);
        status.Text = ModsCli.Ok(r) ? $"{name} was moved to {ModsCli.Str(r, "moved_to")}" : ModsCli.Str(r, "error");
        await RefreshInstalled();
    }

    async Task ShowReadme(string name)
    {
        var r = await cli.Run("readme", name);
        if (!ModsCli.Ok(r)) { status.Text = ModsCli.Str(r, "error"); return; }
        TextWindow("Read me: " + name, ModsCli.Str(r, "text"));
    }

    void TextWindow(string title, string text)
    {
        var w = new Window { Title = title, Owner = this, Width = 640, Height = 480, Background = Background, Foreground = ink, WindowStartupLocation = WindowStartupLocation.CenterOwner };
        w.Content = new TextBox { Text = text, IsReadOnly = true, TextWrapping = TextWrapping.Wrap, VerticalScrollBarVisibility = ScrollBarVisibility.Auto, Margin = new Thickness(12) };
        w.ShowDialog();
    }

    async Task InstallFromFile()
    {
        var dlg = new Microsoft.Win32.OpenFileDialog { Title = "Choose a mod (.zip)", Filter = "Zip archive|*.zip|All files|*.*" };
        if (dlg.ShowDialog(this) != true) return;
        var r = await cli.Run("install", dlg.FileName);
        if (!ModsCli.Ok(r) && ModsCli.Str(r, "error").Contains("code module", StringComparison.Ordinal) &&
            MessageBox.Show(this, ModsCli.Str(r, "error") + "\n\nInstall it anyway? It will do nothing in this game.", "HeyListen", MessageBoxButton.YesNo) == MessageBoxResult.Yes)
            r = await cli.Run("install", dlg.FileName, "--force");
        if (ModsCli.Ok(r))
            status.Text = "Installed: " + string.Join(", ", ModsCli.List(r, "installed").Select(x => x.GetString())) + " " +
                          string.Join(" ", ModsCli.List(r, "warnings").Select(x => x.GetString()));
        else status.Text = ModsCli.Str(r, "error");
        await RefreshInstalled();
    }

    void Rebuild()
    {
        var on = rebuildCodeMods == "on";
        if (MessageBox.Show(this, $"The game will be rebuilt {(on ? "with" : "without")} code mods. {RebuildAbout}\n\nContinue?", "HeyListen", MessageBoxButton.YesNo) != MessageBoxResult.Yes) return;
        Result = (on, true);
        Close();
    }

    // ---- Browse GameBanana ----
    UIElement BuildBrowse()
    {
        var dock = new DockPanel { Margin = new Thickness(0, 10, 0, 0) };
        var notice = Text(GbNotice, 12);
        DockPanel.SetDock(notice, Dock.Top);
        dock.Children.Add(notice);
        var bar = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 8, 0, 8) };
        foreach (var s in Sorts) sort.Items.Add(s.Label);
        sort.SelectedIndex = 0;
        category.Items.Add("All categories");
        category.SelectedIndex = 0;
        search.KeyDown += async (_, e) => { if (e.Key == System.Windows.Input.Key.Return) await LoadPage(1); };
        bar.Children.Add(search);
        bar.Children.Add(sort);
        bar.Children.Add(category);
        bar.Children.Add(Small("Search", async (_, _) => await LoadPage(1)));
        DockPanel.SetDock(bar, Dock.Top);
        dock.Children.Add(bar);
        var nav = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 8, 0, 0) };
        nav.Children.Add(Small("Previous", async (_, _) => { if (gbPage > 1) await LoadPage(gbPage - 1); }));
        nav.Children.Add(pageLabel);
        nav.Children.Add(Small("Next", async (_, _) => { if (gbPage < gbPages) await LoadPage(gbPage + 1); }));
        nav.Children.Add(Small("Check for updates", async (_, _) => await CheckUpdates()));
        DockPanel.SetDock(nav, Dock.Bottom);
        dock.Children.Add(nav);
        dock.Children.Add(new ScrollViewer { Content = gbRows, VerticalScrollBarVisibility = ScrollBarVisibility.Auto });
        return dock;
    }

    async Task LoadCategories()
    {
        var r = await cli.Run("gb", "categories");
        if (!ModsCli.Ok(r)) return;
        foreach (var c in ModsCli.List(r, "categories"))
        {
            var n = ModsCli.Str(c, "name");
            if (n.Length == 0 || categories.ContainsKey(n)) continue;
            categories[n] = ModsCli.Num(c, "id");
            category.Items.Add(n);
        }
    }

    async Task LoadPage(int page)
    {
        var args = new List<string> { "gb", "list", "--page", page.ToString(), "--search=" + search.Text.Trim() };
        if (sort.SelectedIndex >= 0) args.Add("--sort=" + Sorts[sort.SelectedIndex].Alias);
        if (category.SelectedItem is string cn && categories.TryGetValue(cn, out var cid)) { args.Add("--category"); args.Add(cid.ToString()); }
        status.Text = "Asking GameBanana...";
        var r = await cli.Run(args.ToArray());
        if (!ModsCli.Ok(r)) { status.Text = ModsCli.Str(r, "error", "GameBanana did not answer."); return; }
        gbPage = (int)ModsCli.Num(r, "page", 1);
        gbPages = (int)Math.Max(1, ModsCli.Num(r, "pages", 1));
        pageLabel.Text = $"Page {gbPage} of {gbPages} ({ModsCli.Num(r, "total")} mods)";
        var hidden = ModsCli.Num(r, "hidden_adult");
        status.Text = hidden > 0 ? $"{hidden} mod(s) with a content rating are hidden." : "";
        gbRows.Children.Clear();
        var list = ModsCli.List(r, "mods").ToList();
        if (list.Count == 0) gbRows.Children.Add(Text("Nothing found.", 13, soft, null, 8));
        foreach (var m in list) gbRows.Children.Add(GbRow(m));
    }

    UIElement GbRow(JsonElement m)
    {
        var id = ModsCli.Num(m, "id");
        var card = new Border { Background = panel, Padding = new Thickness(8), Margin = new Thickness(0, 0, 0, 6), CornerRadius = new CornerRadius(4) };
        var dock = new DockPanel();
        var picture = new Image { Width = 88, Height = 66, Margin = new Thickness(0, 0, 10, 0), Stretch = Stretch.UniformToFill };
        DockPanel.SetDock(picture, Dock.Left);
        dock.Children.Add(picture);
        var details = Small("Details", async (_, _) => await ShowDetails(id));
        DockPanel.SetDock(details, Dock.Right);
        dock.Children.Add(details);
        var stack = new StackPanel();
        stack.Children.Add(Text(ModsCli.Str(m, "name"), 14, ink, FontWeights.SemiBold));
        var bits = new List<string>();
        if (ModsCli.Str(m, "author").Length > 0) bits.Add("by " + ModsCli.Str(m, "author"));
        if (ModsCli.Str(m, "category").Length > 0) bits.Add(ModsCli.Str(m, "category"));
        if (ModsCli.Str(m, "version").Length > 0) bits.Add("v" + ModsCli.Str(m, "version"));
        bits.Add($"{ModsCli.Num(m, "likes")} likes");
        bits.Add("updated " + Date(ModsCli.Num(m, "updated")));
        stack.Children.Add(Text(string.Join(" · ", bits), 12));
        var marks = new List<string>();
        if (ModsCli.Bool(m, "installed")) marks.Add("Installed");
        if (ModsCli.Bool(m, "maybe_update")) marks.Add("Update available?");
        if (ModsCli.Bool(m, "obsolete")) marks.Add("Obsolete");
        if (marks.Count > 0) stack.Children.Add(Text(string.Join(" · ", marks), 12, good));
        dock.Children.Add(stack);
        card.Child = dock;
        var url = ModsCli.Str(m, "picture_url");
        if (url.Length > 0) _ = LoadPicture(picture, url);   // (only for the rows on screen: the page's own rows, 15 at most)
        return card;
    }

    async Task LoadPicture(Image img, string url)
    {
        var r = await cli.Run("gb", "picture", url);
        if (!ModsCli.Ok(r)) return;
        try
        {
            var bmp = new BitmapImage();
            bmp.BeginInit();
            bmp.CacheOption = BitmapCacheOption.OnLoad;
            bmp.UriSource = new Uri(ModsCli.Str(r, "path"));
            bmp.EndInit();
            img.Source = bmp;
        }
        catch (Exception) { /* a picture that cannot be shown: the row has none */ }
    }

    async Task CheckUpdates()
    {
        var r = await cli.Run("gb", "updates");
        if (!ModsCli.Ok(r)) { status.Text = ModsCli.Str(r, "error"); return; }
        var names = ModsCli.List(r, "updates").Where(u => ModsCli.Bool(u, "update_available")).Select(u => ModsCli.Str(u, "name")).ToList();
        status.Text = names.Count > 0 ? $"{names.Count} update(s) available: {string.Join(", ", names)}" : "Your GameBanana mods are up to date.";
    }

    async Task ShowDetails(long id)
    {
        var d = await cli.Run("gb", "show", id.ToString());
        if (!ModsCli.Ok(d)) { status.Text = ModsCli.Str(d, "error"); return; }
        var win = new Window
        {
            Title = ModsCli.Str(d, "name"), Owner = this, Width = 700, Height = 700, Background = Background, Foreground = ink,
            WindowStartupLocation = WindowStartupLocation.CenterOwner,
        };
        var stack = new StackPanel { Margin = new Thickness(16) };
        stack.Children.Add(Text(ModsCli.Str(d, "name") + (ModsCli.Bool(d, "obsolete") ? "  (obsolete)" : ""), 20, ink, FontWeights.Bold));
        stack.Children.Add(Text($"by {ModsCli.Str(d, "author", "?")} · {ModsCli.Str(d, "category")} · v{ModsCli.Str(d, "version", "?")} · {ModsCli.Num(d, "likes")} likes", 12, soft, null, 4));
        foreach (var c in ModsCli.List(d, "credits"))
            stack.Children.Add(Text($"{ModsCli.Str(c, "group")}: {string.Join(", ", ModsCli.List(c, "authors").Select(a => a.GetString()))}", 12, soft, null, 2));
        var links = new StackPanel { Orientation = Orientation.Horizontal, Margin = new Thickness(0, 8, 0, 8) };
        var page = ModsCli.Str(d, "page_url");
        if (page.StartsWith("https://gamebanana.com/", StringComparison.Ordinal))
            links.Children.Add(Small("Open the page on GameBanana", (_, _) => Process.Start(new ProcessStartInfo(page) { UseShellExecute = true })));
        var author = ModsCli.Str(d, "author_url");
        if (author.StartsWith("https://gamebanana.com/", StringComparison.Ordinal))
            links.Children.Add(Small("The author's page", (_, _) => Process.Start(new ProcessStartInfo(author) { UseShellExecute = true })));
        stack.Children.Add(links);
        // (the author's words are plain text here, tags already taken out by the manager: never a web view, no link is followed by itself)
        var desc = ModsCli.Str(d, "description", "(no description)") + "\n\nLicence (the author's words):\n" + ModsCli.Str(d, "license", "none given: see the page");
        stack.Children.Add(new TextBox { Text = desc, IsReadOnly = true, TextWrapping = TextWrapping.Wrap, Height = 190, VerticalScrollBarVisibility = ScrollBarVisibility.Auto });
        stack.Children.Add(Text("Files (choose one):", 13, ink, FontWeights.SemiBold, 10));
        var progressText = Text("", 12, warn, null, 8);
        var bar = new ProgressBar { Height = 8, Minimum = 0, Maximum = 100, Margin = new Thickness(0, 6, 0, 0) };
        var buttons = new List<Button>();
        foreach (var f in ModsCli.List(d, "files"))
        {
            var fid = ModsCli.Num(f, "id");
            var row = new DockPanel { Margin = new Thickness(0, 2, 0, 2) };
            var install = Small("Install", null!, ModsCli.Bool(f, "installable"));
            install.Click += async (_, _) =>
            {
                foreach (var b in buttons) b.IsEnabled = false;
                await InstallGb(d, fid, null, progressText, bar);
                foreach (var b in buttons) b.IsEnabled = true;
            };
            buttons.Add(install);
            DockPanel.SetDock(install, Dock.Right);
            row.Children.Add(install);
            var label = $"{ModsCli.Str(f, "label")}  ({Size(ModsCli.Num(f, "size"))}, {Date(ModsCli.Num(f, "date"))})";
            row.Children.Add(Text(label, 12));
            stack.Children.Add(row);
            if (!ModsCli.Bool(f, "installable")) stack.Children.Add(Text(ModsCli.Str(f, "refusal"), 12, warn));
        }
        stack.Children.Add(progressText);
        stack.Children.Add(bar);
        var foot = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Right, Margin = new Thickness(0, 10, 0, 0) };
        foot.Children.Add(Small("Cancel the download", (_, _) => gbCts.Cancel()));
        foot.Children.Add(Small("Close", (_, _) => win.Close()));
        stack.Children.Add(foot);
        win.Content = new ScrollViewer { Content = stack, VerticalScrollBarVisibility = ScrollBarVisibility.Auto };
        win.Closed += (_, _) => gbCts.Cancel();
        win.ShowDialog();
    }

    async Task InstallGb(JsonElement d, long fileId, string? variant, TextBlock progressText, ProgressBar bar)
    {
        gbCts = new CancellationTokenSource();
        var args = new List<string> { "gb", "install", ModsCli.Num(d, "id").ToString(), "--file", fileId.ToString(), "--progress" };
        if (variant != null) args.Add("--variant=" + variant);
        progressText.Text = "Starting the download...";
        var r = await cli.RunWith((n, t) => Dispatcher.Invoke(() =>
        {
            progressText.Text = $"Downloading {Size(n)} of {Size(t)}";
            bar.Value = t > 0 ? 100.0 * n / t : 0;
        }), gbCts.Token, args.ToArray());
        if (!ModsCli.Ok(r)) { progressText.Text = ModsCli.Str(r, "error"); return; }
        if (ModsCli.Bool(r, "choose_variant"))
        {
            var pick = Choose(ModsCli.List(r, "variants").Select(v => ModsCli.Str(v, "id")).ToList());
            if (pick != null) await InstallGb(d, fileId, pick, progressText, bar);
            else progressText.Text = "Nothing was installed.";
            return;
        }
        progressText.Text = "Installed " + string.Join(", ", ModsCli.List(r, "installed").Select(x => x.GetString())) + ". " +
                            string.Join(" ", ModsCli.List(r, "warnings").Select(x => x.GetString()));
        await RefreshInstalled();
    }

    /// A small list to pick from (an archive that holds several mods)
    string? Choose(List<string> items)
    {
        string? picked = null;
        var w = new Window { Title = "Which one?", Owner = this, Width = 420, SizeToContent = SizeToContent.Height, Background = Background, Foreground = ink, WindowStartupLocation = WindowStartupLocation.CenterOwner };
        var stack = new StackPanel { Margin = new Thickness(16) };
        stack.Children.Add(Text("This archive holds several mods. Choose one:", 13, ink));
        var lb = new ListBox { Margin = new Thickness(0, 8, 0, 8), MaxHeight = 220 };
        foreach (var i in items) lb.Items.Add(i);
        lb.SelectedIndex = 0;
        stack.Children.Add(lb);
        stack.Children.Add(Small("Install", (_, _) => { picked = lb.SelectedItem as string; w.Close(); }));
        w.Content = stack;
        w.ShowDialog();
        return picked;
    }
}
