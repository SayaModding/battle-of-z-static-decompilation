using System.Runtime.Intrinsics.X86;
using System.Text;
using Microsoft.Win32;

namespace BoZSetup;

/// <summary>What a player sends when the game won't start: CPU features the build needs, the files the launcher
/// uses, and whether antivirus or a download block got in the way. Read by "Report a Problem.bat".</summary>
public static class SystemCheck
{
    public static string Report(string root)
    {
        var s = new StringBuilder();
        void L(string k, object? v) => s.AppendLine($"{k,-22} {v}");
        s.AppendLine("== Battle of Z Static Decompilation: system check ==");
        L("Windows", $"{Environment.OSVersion.Version} ({(Environment.Is64BitOperatingSystem ? "64-bit" : "32-bit")})");
        string cpu = Registry.GetValue(@"HKEY_LOCAL_MACHINE\HARDWARE\DESCRIPTION\System\CentralProcessor\0",
                                       "ProcessorNameString", null) as string ?? "?";
        L("CPU", cpu.Trim());
        L("CPU cores", Environment.ProcessorCount);
        L("SSE4.1", Sse41.IsSupported ? "yes" : "NO (needed)");
        L("AVX2", Avx2.IsSupported ? "yes" : "NO (needed by this build: the game closes at once)");
        L("RAM", $"{GC.GetGCMemoryInfo().TotalAvailableMemoryBytes / (1 << 20)} MB");
        foreach (var dll in new[] { "d3d12.dll", "D3DCOMPILER_47.dll", "XINPUT1_4.dll" })
            L(dll, File.Exists(Path.Combine(Environment.SystemDirectory, dll)) ? "found" : "MISSING");

        string exe = Path.Combine(root, "game", "BoZRecomp.exe");
        L("Folder", root);
        L("Folder path usable", PathIsUsable(root) ? "yes" : "NO (characters the game can't open: move the folder)");
        L("game\\BoZRecomp.exe", File.Exists(exe) ? $"{new FileInfo(exe).Length} bytes" : "MISSING (antivirus quarantine?)");
        if (File.Exists(exe)) L("Download block", HasZone(exe) ? "yes (file is marked as downloaded)" : "no");
        foreach (var dll in new[] { "msvcp140.dll", "vcruntime140.dll", "vcruntime140_1.dll" })
            L("game\\" + dll, File.Exists(Path.Combine(root, "game", dll)) ? "found" : "MISSING");

        string paths = Path.Combine(root, "userdata", "paths.bat");
        if (!File.Exists(paths)) L("Setup", "not done (no userdata\\paths.bat)");
        else
        {
            L("Setup", "done");
            foreach (var line in File.ReadAllLines(paths))
            {
                int eq = line.IndexOf('=');
                if (!line.StartsWith("set ", StringComparison.OrdinalIgnoreCase) || eq < 0) continue;
                string name = line[4..eq].Trim('"', ' '), val = line[(eq + 1)..].Trim('"', ' ');
                string state = name is "PS3_VFS_ROOT" or "BOZ_EBOOT"
                    ? (File.Exists(val) || Directory.Exists(val) ? "exists" : "MISSING") : "";
                L("  " + name, $"{val}  {state}");
                if (name == "PS3_VFS_ROOT")
                {
                    string data = Path.Combine(val, "PS3_GAME", "USRDIR", "data");
                    L("  game data", Directory.Exists(data)
                        ? string.Join(", ", Directory.GetFiles(data).Select(Path.GetFileName))
                        : "MISSING");
                }
            }
        }
        return s.ToString();
    }

    [System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
    static extern int WideCharToMultiByte(uint cp, uint flags, string s, int n, byte[]? o, int on, IntPtr def, out int usedDefault);

    /// <summary>Can this path be written in the PC's ANSI character set without losing a character?</summary>
    public static bool PathIsUsable(string path)
    {
        if (path.All(c => c < 128)) return true;
        const uint WC_NO_BEST_FIT_CHARS = 0x400;
        int n = WideCharToMultiByte(0, WC_NO_BEST_FIT_CHARS, path, path.Length, null, 0, IntPtr.Zero, out int lost);
        return n > 0 && lost == 0;
    }

    /// <summary>Why the game didn't come up, in plain words, for the launcher's message box. log = play / mods.</summary>
    public static string StartFailure(string root, string log)
    {
        var s = new StringBuilder();
        string exe = Path.Combine(root, "game", "BoZRecomp.exe");
        if (!Avx2.IsSupported)
            s.AppendLine("This PC's processor has no AVX2, which this version of the game needs. " +
                         "Processors from about 2013 (Intel 4th generation) or 2015 (AMD Excavator / Ryzen) onward have it.");
        else if (!File.Exists(exe))
            s.AppendLine("game\\BoZRecomp.exe is missing. An antivirus may have removed it: check its quarantine, " +
                         "allow this folder, and unpack the download again.");
        else if (!PathIsUsable(root))
            s.AppendLine("This folder's path has characters the game can't open. Move the whole folder somewhere " +
                         "with plain letters, for example C:\\Games\\Battle of Z.");
        else
        {
            foreach (var dll in new[] { "d3d12.dll", "D3DCOMPILER_47.dll" })
                if (!File.Exists(Path.Combine(Environment.SystemDirectory, dll)))
                    s.AppendLine($"Windows is missing {dll}: the game needs Windows 10 or 11 with DirectX 12.");
            if (s.Length == 0)
                s.AppendLine("The game closed before it could show its window. Common causes: a graphics card or driver " +
                             "without DirectX 12, or an antivirus blocking the game.");
        }
        string err = Path.Combine(root, "game", log + ".err");
        try
        {
            if (File.Exists(err))
            {
                var tail = File.ReadLines(err).Where(l => l.Trim().Length > 0).TakeLast(4).Select(l => l.Length > 160 ? l[..160] : l).ToList();
                if (tail.Count > 0) { s.AppendLine(); s.AppendLine("Last lines of the game's log:"); foreach (var l in tail) s.AppendLine("  " + l); }
            }
        }
        catch (IOException) { }
        s.AppendLine();
        s.Append("To get help, run \"Report a Problem.bat\" in this folder and send the file it opens.");
        return s.ToString();
    }

    static bool HasZone(string file)
    {
        try { using var f = new FileStream(file + ":Zone.Identifier", FileMode.Open, FileAccess.Read); return true; }
        catch (Exception) { return false; }
    }
}
