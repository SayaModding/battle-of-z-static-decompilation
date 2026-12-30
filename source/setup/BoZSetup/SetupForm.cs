using System.Drawing.Drawing2D;

namespace BoZSetup;

/// <summary>
/// First-run setup: page 1 picks the game folder, page 2 the (optional) DLC, page 3 installs.
/// Arguments: --root DIR (default: current directory), --game DIR / --dlc DIR (prefill),
/// --auto (install the prefilled choices without asking), --screenshot DIR (save each page as a PNG and exit).
/// </summary>
public sealed class SetupForm : Form
{
    static readonly Color Bg = Color.FromArgb(18, 20, 28), Field = Color.FromArgb(34, 38, 50),
        Text1 = Color.FromArgb(232, 232, 236), Muted = Color.FromArgb(138, 143, 163),
        Accent = Color.FromArgb(200, 132, 44), AccentOff = Color.FromArgb(110, 80, 40),
        Dark = Color.FromArgb(42, 47, 61), Good = Color.FromArgb(120, 200, 120), Bad = Color.FromArgb(230, 110, 100);

    readonly string root;
    readonly Panel gamePage, dlcPage, donePage;
    readonly TextBox gameBox, dlcBox;
    readonly Label gameStatus, dlcStatus, doneText;
    readonly PictureBox icon;
    readonly Button closeBtn, backBtn, skipBtn, nextBtn;
    string? ps3Game, dlcDir;
    int page;   // 0 game, 1 dlc, 2 done

    public SetupForm(string[] args)
    {
        string? Arg(string k) { int i = Array.IndexOf(args, k); return i >= 0 && i + 1 < args.Length ? args[i + 1] : null; }
        root = Path.GetFullPath(Arg("--root") ?? Environment.CurrentDirectory);

        // Layout below is in 96-dpi pixels; scale all of it (not just the fonts) with the display.
        AutoScaleDimensions = new SizeF(96f, 96f);
        AutoScaleMode = AutoScaleMode.Dpi;
        Text = "Battle of Z Static Decompilation - Setup";
        BackColor = Bg; ForeColor = Text1;
        Font = new Font("Segoe UI", 10f);
        ClientSize = new Size(760, 610);
        FormBorderStyle = FormBorderStyle.FixedSingle;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        AllowDrop = true;
        DragEnter += (_, e) => e.Effect = e.Data?.GetDataPresent(DataFormats.FileDrop) == true ? DragDropEffects.Copy : DragDropEffects.None;
        DragDrop += (_, e) =>
        {
            if (e.Data?.GetData(DataFormats.FileDrop) is not string[] f || f.Length == 0) return;
            string d = Directory.Exists(f[0]) ? f[0] : Path.GetDirectoryName(f[0])!;
            if (page == 0) SetGame(IsoImage.LooksLikeIso(f[0]) ? f[0] : d); else if (page == 1) SetDlc(d);
        };

        // ---- page 1: the game ----
        gamePage = NewPage();
        Heading(gamePage, "Battle of Z Static Decompilation", "This sets the game up on your computer from your own copy.");
        Body(gamePage, 150,
            "Choose your Battle of Z game: the USA disc version (BLUS31314), either the folder that has " +
            "PS3_GAME inside it or a disc image (.iso file). A folder stays where it is; a disc image is " +
            "copied out into this folder. Nothing is downloaded.");
        gameBox = PathRow(gamePage, 240, "Game folder or ISO file", () => Browse("Choose the folder with PS3_GAME inside", SetGame));
        var isoLink = new LinkLabel
        {
            Text = "ISO file...", Location = new Point(574, 308), AutoSize = true,
            LinkColor = Accent, ActiveLinkColor = Text1, VisitedLinkColor = Accent,
        };
        isoLink.LinkClicked += (_, _) =>
        {
            using var d = new OpenFileDialog { Title = "Choose the Battle of Z disc image", Filter = "Disc images (*.iso)|*.iso|All files (*.*)|*.*" };
            if (d.ShowDialog(this) == DialogResult.OK) SetGame(d.FileName);
        };
        gamePage.Controls.Add(isoLink);
        gameBox.PlaceholderText = "drop the folder or the .iso file on this window, or browse";
        gameStatus = Status(gamePage, 330);
        icon = new PictureBox { Location = new Point(48, 376), Size = new Size(300, 140), SizeMode = PictureBoxSizeMode.Zoom, BackColor = Bg };
        gamePage.Controls.Add(icon);

        // ---- page 2: DLC ----
        dlcPage = NewPage();
        Heading(dlcPage, "Downloadable content", "Optional. Skip this if you don't own the DLC.");
        Body(dlcPage, 150,
            "Choose the folder with your DLC key files (keys_00.edat, keys_01.edat, keys_02.edat). In RPCS3 they are in " +
            "dev_hdd0\\game\\NPUB31322\\USRDIR\\dlc. You can also choose your RPCS3 folder and setup finds them.");
        dlcBox = PathRow(dlcPage, 260, "DLC folder", () => Browse("Choose your DLC folder (or your RPCS3 folder)", SetDlc));
        dlcStatus = Status(dlcPage, 350);

        // ---- page 3: install ----
        donePage = NewPage();
        Heading(donePage, "Setting up", "This takes a few seconds.");
        doneText = new Label { Location = new Point(48, 150), Size = new Size(664, 360), ForeColor = Text1 };
        donePage.Controls.Add(doneText);

        // ---- footer: its own bar, so display scaling can't push the buttons off the window ----
        var footer = new Panel { Width = 760, Dock = DockStyle.Bottom, Height = 80, BackColor = Bg };   // width first: the buttons anchor to its right edge
        closeBtn = Btn("Close", Dark, new Point(470, 14), (_, _) => Close());
        backBtn = Btn("Back", Dark, new Point(330, 14), (_, _) => Show(0));
        skipBtn = Btn("Skip", Dark, new Point(470, 14), (_, _) => { dlcDir = null; Show(2); });
        nextBtn = Btn("Next", Accent, new Point(610, 14), (_, _) => Next());
        foreach (var b in new[] { closeBtn, backBtn, skipBtn, nextBtn }) { b.Anchor = AnchorStyles.Top | AnchorStyles.Right; footer.Controls.Add(b); }
        Controls.Add(footer);
        footer.SendToBack();
        foreach (var p in new[] { gamePage, dlcPage, donePage }) p.BringToFront();

        if (Arg("--game") is string g) SetGame(g);
        if (Arg("--dlc") is string dl) SetDlc(dl);
        Show(0);

        string? shots = Arg("--screenshot");
        bool auto = args.Contains("--auto");
        if (shots != null)
        {
            StartPosition = FormStartPosition.Manual;   // tests: off-screen, never over the player's desktop
            Location = new Point(-4000, -4000);
            ShowInTaskbar = false;
        }
        if (shots != null || auto)
            Shown += (_, _) =>
            {
                if (shots != null)
                {
                    Directory.CreateDirectory(shots);
                    Snap(Path.Combine(shots, "setup_1_game.png"));
                    Show(1); Snap(Path.Combine(shots, "setup_2_dlc.png"));
                }
                if (auto) { Show(2); }
                if (shots != null) Snap(Path.Combine(shots, "setup_3_done.png"));
                Close();
            };
    }

    Panel NewPage()
    {
        var p = new Panel { Dock = DockStyle.Fill, BackColor = Bg };
        Controls.Add(p);
        return p;
    }

    void Heading(Panel p, string title, string sub)
    {
        p.Controls.Add(new Label { Text = title, Font = new Font("Segoe UI", 22f), ForeColor = Text1, Location = new Point(44, 40), AutoSize = true });
        p.Controls.Add(new Label { Text = sub, ForeColor = Muted, Location = new Point(48, 96), AutoSize = true });
    }

    void Body(Panel p, int y, string text) =>
        p.Controls.Add(new Label { Text = text, ForeColor = Text1, Location = new Point(48, y), Size = new Size(664, 70) });

    TextBox PathRow(Panel p, int y, string label, Action browse)
    {
        p.Controls.Add(new Label { Text = label, ForeColor = Text1, Location = new Point(48, y), AutoSize = true });
        var box = new TextBox
        {
            Location = new Point(48, y + 30), Size = new Size(510, 30), BackColor = Field, ForeColor = Text1,
            BorderStyle = BorderStyle.FixedSingle, PlaceholderText = "drop the folder on this window, or browse",
        };
        box.Leave += (_, _) => { if (box == gameBox) SetGame(box.Text); else SetDlc(box.Text); };
        p.Controls.Add(box);
        var b = Btn("Browse...", Accent, new Point(572, y + 26), (_, _) => browse());
        b.Size = new Size(140, 38);
        p.Controls.Add(b);
        return box;
    }

    Label Status(Panel p, int y)
    {
        var l = new Label { Location = new Point(48, y), Size = new Size(664, 44), ForeColor = Muted };
        p.Controls.Add(l);
        return l;
    }

    static Button Btn(string text, Color color, Point at, EventHandler click)
    {
        var b = new Button
        {
            Text = text, Location = at, Size = new Size(130, 46), FlatStyle = FlatStyle.Flat,
            BackColor = color, ForeColor = Color.White, Cursor = Cursors.Hand,
        };
        b.FlatAppearance.BorderSize = 0;
        b.Click += click;
        return b;
    }

    void Browse(string title, Action<string> set)
    {
        using var d = new FolderBrowserDialog { Description = title, UseDescriptionForTitle = true };
        if (d.ShowDialog(this) == DialogResult.OK) set(d.SelectedPath);
    }

    void SetGame(string path)
    {
        gameBox.Text = path;
        var c = Installer.CheckGame(path);
        ps3Game = c.Ps3Game;
        gameStatus.Text = (c.Ps3Game != null ? "✓ " : "✗ ") + c.Message;
        gameStatus.ForeColor = c.Ps3Game != null ? Good : Bad;
        icon.Image?.Dispose();
        icon.Image = null;
        try
        {
            if (c.Icon != null)
                using (var s = File.OpenRead(c.Icon)) icon.Image = new Bitmap(Image.FromStream(s));   // the player's own ICON0
            else if (c.IconBytes != null)
                using (var s = new MemoryStream(c.IconBytes)) icon.Image = new Bitmap(Image.FromStream(s));
        }
        catch (Exception) { icon.Image = null; }   // a damaged picture is no reason to stop
        UpdateButtons();
    }

    void SetDlc(string path)
    {
        dlcBox.Text = path;
        dlcDir = Installer.FindDlc(path);
        int n = dlcDir != null ? Installer.CountKeys(dlcDir) : 0;
        dlcStatus.Text = dlcDir != null && n > 0
            ? $"✓ Found {n} of {Installer.DlcKeys.Length} DLC key files in {dlcDir}"
            : "✗ No DLC key files (keys_00.edat ...) in that folder.";
        dlcStatus.ForeColor = dlcDir != null && n > 0 ? Good : Bad;
        if (n == 0) dlcDir = null;
        UpdateButtons();
    }

    void Show(int p)
    {
        page = p;
        gamePage.Visible = p == 0; dlcPage.Visible = p == 1; donePage.Visible = p == 2;
        closeBtn.Visible = p == 0 || p == 2;
        backBtn.Visible = p == 1;
        skipBtn.Visible = p == 1;
        closeBtn.Left = p == 2 ? nextBtn.Left : skipBtn.Left;
        nextBtn.Visible = p != 2;
        nextBtn.Text = p == 1 ? "Install" : "Next";
        UpdateButtons();
        if (p == 2) RunInstall();
    }

    void UpdateButtons()
    {
        bool ok = page == 0 ? ps3Game != null : page == 1 ? dlcDir != null : true;
        nextBtn.Enabled = ok;
        nextBtn.BackColor = ok ? Accent : AccentOff;
    }

    void Next() { if (page == 0) Show(1); else if (page == 1) Show(2); }

    void RunInstall()
    {
        closeBtn.Enabled = false;
        var lines = new List<string>();
        void Log(string s) { lines.Add(s); doneText.Text = string.Join(Environment.NewLine, lines); doneText.Refresh(); }
        try
        {
            Installer.Install(root, ps3Game!, dlcDir, Log);
            Log("");
            Log("Battle of Z is set up. Close this window; the game starts next.");
            doneText.ForeColor = Text1;
        }
        catch (Exception ex)
        {
            Log("");
            Log("Setup failed: " + ex.Message);
            doneText.ForeColor = Bad;
            Environment.ExitCode = 1;
        }
        closeBtn.Enabled = true;
    }

    void Snap(string file)
    {
        Refresh();
        using var bmp = new Bitmap(Width, Height);   // DrawToBitmap draws the whole window, title bar included
        DrawToBitmap(bmp, new Rectangle(Point.Empty, Size));
        bmp.Save(file);
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        base.OnPaint(e);
        e.Graphics.SmoothingMode = SmoothingMode.AntiAlias;
    }
}
