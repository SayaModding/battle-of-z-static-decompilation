using System.Diagnostics;
using System.Security.Cryptography;

namespace BoZSetup;

/// <summary>
/// Checks the player's own game and DLC and lays them out for the recomp, under
/// &lt;root&gt;\userdata:
///   EBOOT.elf                          the decrypted EBOOT
///   vfs\PS3_GAME                       a junction to the player's PS3_GAME folder (nothing copied)
///   vfs\game\NPUB31322\USRDIR\dlc      the DLC key files, copied
///   paths.bat                          PS3_VFS_ROOT and BOZ_EBOOT, for the launchers
/// </summary>
public static class Installer
{
    public const string TitleId = "BLUS31314";
    public const string DlcGameId = "NPUB31322";
    // SHA-256 of the decrypted 01.00 USA EBOOT the recomp was lifted from.
    public const string ElfSha256 = "3BE6CF064BD300C860D854CFB9B6FA31E306F6329B23B41EF68B4EDA936F9BCF";
    public static readonly string[] DlcKeys = { "keys_00.edat", "keys_01.edat", "keys_02.edat" };

    /// <summary>Ps3Game: the PS3_GAME folder, or the .iso file the game will be copied out of.</summary>
    public record GameCheck(string? Ps3Game, string Message, string? Icon, byte[]? IconBytes = null);

    const string IsoGameDir = "game_from_iso";   // under userdata: the game copied out of a disc image

    /// <summary>Finds PS3_GAME in or at the chosen folder and checks it is the right game.</summary>
    public static GameCheck CheckGame(string chosen)
    {
        if (!string.IsNullOrWhiteSpace(chosen) && IsoImage.LooksLikeIso(chosen)) return CheckIso(chosen);
        if (!string.IsNullOrWhiteSpace(chosen) && File.Exists(chosen))
            return new(null, "That is a file. Choose the game folder (the one with PS3_GAME inside), or a disc image (.iso).", null);
        if (string.IsNullOrWhiteSpace(chosen) || !Directory.Exists(chosen))
            return new(null, "That folder doesn't exist.", null);
        string[] candidates = { Path.Combine(chosen, "PS3_GAME"), chosen };
        foreach (var c in candidates)
        {
            string sfo = Path.Combine(c, "PARAM.SFO"), eboot = Path.Combine(c, "USRDIR", "EBOOT.BIN");
            if (!File.Exists(sfo) || !File.Exists(eboot)) continue;
            byte[] sfoBytes = File.ReadAllBytes(sfo);
            var p = Sfo.Read(sfoBytes);
            string id = GameId(p, sfoBytes);
            string title = p.GetValueOrDefault("TITLE") as string ?? "?";
            string icon = Path.Combine(c, "ICON0.PNG");
            if (id == DlcGameId)
                return new(null, "This is the PSN (digital) version. Only the USA disc version (BLUS31314) is supported for now.", File.Exists(icon) ? icon : null);
            if (id != "" && id != TitleId)
                return new(null, $"This is {title} ({id}). The static decompilation needs Battle of Z, USA disc ({TitleId}).", File.Exists(icon) ? icon : null);
            if (!Directory.Exists(Path.Combine(c, "USRDIR", "data")))
                return new(null, "The game's data folder (PS3_GAME\\USRDIR\\data) is missing.", File.Exists(icon) ? icon : null);
            return new(c, Found(title, id, p), File.Exists(icon) ? icon : null);
        }
        // a folder that only holds the disc image: use it instead of saying "no PS3_GAME"
        try
        {
            var isos = Directory.GetFiles(chosen, "*.iso");
            if (isos.Length == 1) return CheckIso(isos[0]);
            if (isos.Length > 1)
                return new(null, "No PS3_GAME folder here, but several .iso files. Choose the Battle of Z one with \"ISO file...\".", null);
        }
        catch (IOException) { }
        catch (UnauthorizedAccessException) { }
        return new(null, "No PS3_GAME folder here. Choose the folder that has PS3_GAME inside it, or the game's .iso file.", null);
    }

    /// <summary>Checks a disc image: is it this game, and can its files be read (not still encrypted)?</summary>
    public static GameCheck CheckIso(string iso)
    {
        try
        {
            using var img = new IsoImage(iso);
            var sfoE = img.Find("PS3_GAME/PARAM.SFO");
            var ebootE = img.Find("PS3_GAME/USRDIR/EBOOT.BIN");
            if (sfoE == null || ebootE == null)
                return new(null, "This disc image has no PS3_GAME folder in it: it isn't a PS3 game disc.", null);
            var sfo = img.Read(sfoE, 1 << 20);
            var eb = img.Read(ebootE, 4);
            bool sfoOk = sfo.Length >= 20 && sfo[0] == 0 && sfo[1] == (byte)'P' && sfo[2] == (byte)'S' && sfo[3] == (byte)'F';
            bool ebOk = eb.Length == 4 && eb[0] == (byte)'S' && eb[1] == (byte)'C' && eb[2] == (byte)'E' && eb[3] == 0;
            if (!sfoOk || !ebOk)
                return new(null, "This disc image is still encrypted (a raw disc dump), so its files can't be read. " +
                                 "Use a decrypted image, or extract the game to a folder and choose that.", null);
            var p = Sfo.Read(sfo);
            string id = GameId(p, sfo);
            string title = p.GetValueOrDefault("TITLE") as string ?? "?";
            var iconE = img.Find("PS3_GAME/ICON0.PNG");
            byte[]? icon = iconE != null && iconE.Size < (8 << 20) ? img.Read(iconE) : null;
            if (id != "" && id != TitleId)
                return new(null, $"This is {title} ({id}). The static decompilation needs Battle of Z, USA disc ({TitleId}).", null, icon);
            if (!img.Entries.Any(e => e.Path.StartsWith("PS3_GAME/USRDIR/data/", StringComparison.OrdinalIgnoreCase)))
                return new(null, "The game's data folder (PS3_GAME\\USRDIR\\data) is missing from this disc image.", null, icon);
            long bytes = img.Entries.Where(IsGameFile).Sum(e => e.Size);
            return new(iso, Found(title, id, p).TrimEnd('.') + " in a disc image. " +
                            $"Setup will copy the game out of it ({bytes / 1e9:0.0} GB) into this folder.", null, icon);
        }
        catch (Exception ex) when (ex is IOException or InvalidDataException or UnauthorizedAccessException)
        {
            return new(null, "Can't read this disc image: " + ex.Message, null);
        }
    }

    static bool IsGameFile(IsoImage.Entry e) =>
        !e.IsDir && e.Path.StartsWith("PS3_GAME/", StringComparison.OrdinalIgnoreCase);

    /// <summary>Copies PS3_GAME out of a disc image into userdata\game_from_iso. Files already there with the right
    /// size are kept, so running setup again doesn't copy everything twice.</summary>
    static string ExtractIso(string iso, string user, Action<string> log)
    {
        string dest = Path.Combine(user, IsoGameDir);
        using var img = new IsoImage(iso);
        var files = img.Entries.Where(IsGameFile).ToList();
        var todo = files.Where(e => { var f = new FileInfo(Path.Combine(dest, e.Path)); return !f.Exists || f.Length != e.Size; }).ToList();
        long total = todo.Sum(e => e.Size);
        if (todo.Count == 0) { log("The game was already copied out of the disc image."); return Path.Combine(dest, "PS3_GAME"); }
        Directory.CreateDirectory(dest);
        long free = new DriveInfo(Path.GetPathRoot(Path.GetFullPath(dest))!).AvailableFreeSpace;
        if (free < total + (256L << 20))
            throw new IOException($"Not enough free space to copy the game out of the disc image: {total / 1e9:0.0} GB needed, " +
                                  $"{free / 1e9:0.0} GB free on this drive. Free some space, or move this folder to a bigger drive.");
        log($"Copying the game out of the disc image ({total / 1e9:0.0} GB). This can take a few minutes...");
        long done = 0; int shown = 0;
        string root = Path.GetFullPath(dest) + Path.DirectorySeparatorChar;
        foreach (var e in todo)
        {
            string target = Path.GetFullPath(Path.Combine(dest, e.Path));
            if (!target.StartsWith(root, StringComparison.OrdinalIgnoreCase)) continue;   // a name that tries to leave the folder
            img.Extract(e, target, n =>
            {
                done += n;
                int pct = total > 0 ? (int)(done * 100 / total) : 100;
                if (pct >= shown + 10) { shown = pct / 10 * 10; log($"  {shown}%"); }
            });
        }
        log($"Copied {todo.Count} files.");
        return Path.Combine(dest, "PS3_GAME");
    }

    /// <summary>The game's ID from PARAM.SFO. Some dumps have a PARAM.SFO without a readable TITLE_ID entry (seen in a
    /// player's JB folder: the title was there, the ID was not); then the ID is looked for anywhere in the file, and
    /// "" means "not stated". Setup doesn't refuse such a game: whether it is the right one is decided by the EBOOT
    /// check during install, which is exact.</summary>
    static string GameId(Dictionary<string, object> p, byte[] sfo)
    {
        foreach (var kv in p)
            if (kv.Key.Trim().Equals("TITLE_ID", StringComparison.OrdinalIgnoreCase) && kv.Value is string v && v.Trim().Length > 0)
                return v.Trim().Replace("-", "").ToUpperInvariant();
        // four capitals + five digits, optionally with a dash (BLUS31314 / BLUS-31314)
        for (int i = 0; i + 9 <= sfo.Length; i++)
        {
            int j = i, letters = 0, digits = 0;
            while (j < sfo.Length && letters < 4 && sfo[j] >= 'A' && sfo[j] <= 'Z') { j++; letters++; }
            if (letters != 4) continue;
            if (j < sfo.Length && sfo[j] == '-') j++;
            while (j < sfo.Length && digits < 5 && sfo[j] >= '0' && sfo[j] <= '9') { j++; digits++; }
            if (digits == 5 && (i == 0 || sfo[i - 1] == 0) && (j >= sfo.Length || sfo[j] == 0))
                return System.Text.Encoding.ASCII.GetString(sfo, i, j - i).Replace("-", "");
        }
        return "";
    }

    static string Found(string title, string id, Dictionary<string, object> p)
    {
        string ver = p.GetValueOrDefault("APP_VER") as string ?? "";
        if (id == "")
            return $"Found {title}. Its PARAM.SFO doesn't say which release it is; setup checks that during install.";
        return ver.Length > 0 ? $"Found {title} ({id}, version {ver})." : $"Found {title} ({id}).";
    }

    /// <summary>The folder holding the DLC key files: the chosen one, or one inside it.</summary>
    public static string? FindDlc(string chosen)
    {
        if (string.IsNullOrWhiteSpace(chosen) || !Directory.Exists(chosen)) return null;
        if (HasKeys(chosen)) return chosen;
        try
        {
            // RPCS3 keeps them in dev_hdd0\game\NPUB31322\USRDIR\dlc.
            string direct = Path.Combine(chosen, "dev_hdd0", "game", DlcGameId, "USRDIR", "dlc");
            if (HasKeys(direct)) return direct;
            foreach (var d in Directory.EnumerateDirectories(chosen, "dlc", new EnumerationOptions
                     { RecurseSubdirectories = true, MaxRecursionDepth = 6, IgnoreInaccessible = true }))
                if (HasKeys(d)) return d;
        }
        catch (IOException) { }
        return null;
    }

    static bool HasKeys(string dir) =>
        Directory.Exists(dir) && DlcKeys.Any(k => File.Exists(Path.Combine(dir, k)));

    public static int CountKeys(string dir) => DlcKeys.Count(k => IsEdat(Path.Combine(dir, k)));

    static bool IsEdat(string f)
    {
        if (!File.Exists(f)) return false;
        using var s = File.OpenRead(f);
        var m = new byte[4];
        return s.Read(m, 0, 4) == 4 && m[0] == (byte)'N' && m[1] == (byte)'P' && m[2] == (byte)'D' && m[3] == 0;
    }

    public static void Install(string root, string ps3Game, string? dlc, Action<string> log)
    {
        string user = Path.Combine(root, "userdata");
        string vfs = Path.Combine(user, "vfs");
        // The game reads its paths in the PC's own (ANSI) character set. A folder name with characters outside it
        // (say Japanese on a Western Windows) can't be opened at all: the game would close at once with no message.
        if (!SystemCheck.PathIsUsable(root))
            throw new IOException("This folder's path has characters the game can't open:\r\n" + root +
                                  "\r\nMove the whole folder somewhere with plain letters, for example C:\\Games\\Battle of Z, and start again.");
        Directory.CreateDirectory(vfs);

        if (IsoImage.LooksLikeIso(ps3Game)) ps3Game = ExtractIso(ps3Game, user, log);
        else
        {
            // a game folder was chosen: an earlier copy out of a disc image is no longer used
            string old = Path.Combine(user, IsoGameDir);
            if (Directory.Exists(old) && !Path.GetFullPath(ps3Game).StartsWith(Path.GetFullPath(old), StringComparison.OrdinalIgnoreCase))
                log($"Note: {old} (copied from a disc image earlier) is not used any more and can be deleted.");
        }

        log("Decrypting EBOOT.BIN...");
        byte[] elf = SelfDecrypter.Decrypt(File.ReadAllBytes(Path.Combine(ps3Game, "USRDIR", "EBOOT.BIN")));
        string hash = Convert.ToHexString(SHA256.HashData(elf));
        if (hash != ElfSha256)
            throw new InvalidDataException("This game's EBOOT.BIN isn't the one this static decompilation was built from (USA disc BLUS31314, version 01.00, " +
                                           "unmodified). A different region, an updated or a patched EBOOT can't be used.");
        string elfPath = Path.Combine(user, "EBOOT.elf");
        File.WriteAllBytes(elfPath, elf);
        log("EBOOT decrypted and checked.");

        log("Linking the game folder...");
        string link = Path.Combine(vfs, "PS3_GAME");
        RemoveLink(link, log);
        Junction(link, ps3Game);

        string dlcDir = Path.Combine(vfs, "game", DlcGameId, "USRDIR", "dlc");
        if (dlc != null)
        {
            Directory.CreateDirectory(dlcDir);
            int n = 0;
            foreach (var k in DlcKeys)
            {
                string src = Path.Combine(dlc, k);
                if (!IsEdat(src)) continue;
                File.Copy(src, Path.Combine(dlcDir, k), true);
                n++;
            }
            log($"DLC: copied {n} of {DlcKeys.Length} key files.");
        }
        else
        {
            if (Directory.Exists(dlcDir)) foreach (var k in DlcKeys) File.Delete(Path.Combine(dlcDir, k));
            log("DLC: skipped.");
        }

        // Online-only Nickname row patches from older builds: not used any more.
        string patches = Path.Combine(user, "patches");
        if (Directory.Exists(patches)) Directory.Delete(patches, true);

        File.WriteAllText(Path.Combine(user, "paths.bat"),
            "@rem Written by BoZSetup. Run setup again to change these.\r\n" +
            $"set \"PS3_VFS_ROOT={vfs.Replace('\\', '/')}\"\r\n" +
            $"set \"BOZ_EBOOT={elfPath.Replace('\\', '/')}\"\r\n");
        log("Done.");
    }

    /// <summary>Removes a junction left by an earlier setup, never what it points to. A real folder there (an archiver
    /// followed the link when this folder was copied or shared) is moved aside, never deleted.</summary>
    static void RemoveLink(string path, Action<string> log)
    {
        var info = new DirectoryInfo(path);
        if (!info.Exists) return;
        if (info.LinkTarget == null && !info.Attributes.HasFlag(FileAttributes.ReparsePoint))
        {
            string aside = path + " (copied game files - not used, can be deleted)";
            for (int i = 2; Directory.Exists(aside); i++) aside = path + $" (copied game files {i} - not used, can be deleted)";
            info.MoveTo(aside);
            log($"Moved a copied PS3_GAME folder (not a link) out of the way: {aside}");
            return;
        }
        info.Delete();   // non-recursive: removes the link only
    }

    static void Junction(string link, string target)
    {
        var psi = new ProcessStartInfo("cmd.exe", $"/c mklink /J \"{link}\" \"{target}\"")
        { CreateNoWindow = true, UseShellExecute = false, RedirectStandardOutput = true, RedirectStandardError = true };
        using var p = Process.Start(psi)!;
        string err = p.StandardError.ReadToEnd();
        p.WaitForExit();
        if (p.ExitCode != 0) throw new IOException("Could not link the game folder: " + err.Trim());
    }
}
