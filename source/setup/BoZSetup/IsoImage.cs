using System.Buffers.Binary;
using System.Text;

namespace BoZSetup;

/// <summary>
/// Reads the files of a disc image (.iso, ISO 9660, with Joliet names when the image has them).
/// Enough for a PS3 game disc image: nested folders, long names, files in several extents (over 4 GB).
/// It does not decrypt: an image that is still encrypted (a raw disc dump) is recognised by the caller,
/// because its PARAM.SFO does not read as one.
/// </summary>
public sealed class IsoImage : IDisposable
{
    public sealed record Entry(string Path, bool IsDir, long Size, List<(long Lba, long Length)> Extents);

    const int Sector = 2048;
    readonly FileStream fs;
    readonly List<Entry> entries = new();

    public IReadOnlyList<Entry> Entries => entries;

    public static bool LooksLikeIso(string path) =>
        File.Exists(path) && System.IO.Path.GetExtension(path).Equals(".iso", StringComparison.OrdinalIgnoreCase);

    public IsoImage(string path)
    {
        fs = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20, FileOptions.SequentialScan);
        byte[] pvdRoot = null!, jolietRoot = null!;
        var d = new byte[Sector];
        for (int s = 16; s < 64; s++)
        {
            if (!ReadAt((long)s * Sector, d, Sector)) break;
            if (d[1] != (byte)'C' || d[2] != (byte)'D' || d[3] != (byte)'0' || d[4] != (byte)'0' || d[5] != (byte)'1') break;
            if (d[0] == 255) break;
            if (d[0] == 1 && pvdRoot == null) pvdRoot = d.AsSpan(156, 34).ToArray();
            // Joliet: a supplementary descriptor with the escape sequence %/@, %/C or %/E
            if (d[0] == 2 && d[88] == 0x25 && d[89] == 0x2F && (d[90] == 0x40 || d[90] == 0x43 || d[90] == 0x45))
                jolietRoot = d.AsSpan(156, 34).ToArray();
        }
        if (pvdRoot == null) throw new InvalidDataException("This file is not a disc image (no ISO 9660 volume in it).");
        bool joliet = jolietRoot != null;
        byte[] root = joliet ? jolietRoot! : pvdRoot;
        Walk("", BinaryPrimitives.ReadUInt32LittleEndian(root.AsSpan(2)), BinaryPrimitives.ReadUInt32LittleEndian(root.AsSpan(10)), joliet, 0);
    }

    void Walk(string prefix, long lba, long size, bool joliet, int depth)
    {
        if (depth > 24 || size <= 0 || size > (64L << 20)) return;
        var dir = new byte[size];
        if (!ReadAt(lba * Sector, dir, (int)size)) return;
        Entry? open = null;   // a file whose earlier extent said "more follow"
        for (int o = 0; o < dir.Length;)
        {
            int len = dir[o];
            if (len == 0) { o = (o / Sector + 1) * Sector; continue; }   // records don't cross sectors
            if (o + len > dir.Length || len < 34) break;
            long eLba = BinaryPrimitives.ReadUInt32LittleEndian(dir.AsSpan(o + 2));
            long eLen = BinaryPrimitives.ReadUInt32LittleEndian(dir.AsSpan(o + 10));
            int flags = dir[o + 25], nl = dir[o + 32];
            if (!(nl == 1 && dir[o + 33] <= 1))   // not "." or ".."
            {
                string name = joliet ? Encoding.BigEndianUnicode.GetString(dir, o + 33, nl & ~1)
                                     : Encoding.ASCII.GetString(dir, o + 33, nl);
                int semi = name.LastIndexOf(';');
                if (semi > 0) name = name[..semi];
                if (!joliet) name = name.TrimEnd('.');
                string path = prefix.Length == 0 ? name : prefix + "/" + name;
                if ((flags & 2) != 0)
                {
                    entries.Add(new Entry(path, true, 0, new()));
                    Walk(path, eLba, eLen, joliet, depth + 1);
                    open = null;
                }
                else
                {
                    if (open != null && open.Path == path)
                    {
                        open.Extents.Add((eLba, eLen));
                        entries[^1] = open = open with { Size = open.Size + eLen };
                    }
                    else
                    {
                        open = new Entry(path, false, eLen, new() { (eLba, eLen) });
                        entries.Add(open);
                    }
                    if ((flags & 0x80) == 0) open = null;   // last (or only) extent of this file
                }
            }
            o += len;
        }
    }

    public Entry? Find(string path) =>
        entries.FirstOrDefault(e => e.Path.Equals(path, StringComparison.OrdinalIgnoreCase));

    /// <summary>The first <paramref name="max"/> bytes of a file (all of it when it is smaller).</summary>
    public byte[] Read(Entry e, int max = int.MaxValue)
    {
        int n = (int)Math.Min(e.Size, max);
        var b = new byte[n];
        int done = 0;
        foreach (var (lba, length) in e.Extents)
        {
            if (done >= n) break;
            int take = (int)Math.Min(length, n - done);
            if (!ReadAt(lba * Sector, b.AsSpan(done, take))) throw new EndOfStreamException("The disc image ends too early: it is incomplete.");
            done += take;
        }
        return b;
    }

    /// <summary>Copies a file out of the image. <paramref name="moved"/> is told how many bytes each step wrote.</summary>
    public void Extract(Entry e, string dest, Action<long>? moved = null)
    {
        Directory.CreateDirectory(System.IO.Path.GetDirectoryName(dest)!);
        var buf = new byte[1 << 20];
        using var o = new FileStream(dest, FileMode.Create, FileAccess.Write, FileShare.None, 1 << 20);
        foreach (var (lba, length) in e.Extents)
        {
            long left = length;
            fs.Position = lba * Sector;
            while (left > 0)
            {
                int r = fs.Read(buf, 0, (int)Math.Min(buf.Length, left));
                if (r <= 0) throw new EndOfStreamException("The disc image ends too early: it is incomplete.");
                o.Write(buf, 0, r);
                left -= r;
                moved?.Invoke(r);
            }
        }
    }

    bool ReadAt(long pos, byte[] b, int n) => ReadAt(pos, b.AsSpan(0, n));

    bool ReadAt(long pos, Span<byte> b)
    {
        if (pos < 0 || pos + b.Length > fs.Length) return false;
        fs.Position = pos;
        int done = 0;
        while (done < b.Length)
        {
            int r = fs.Read(b[done..]);
            if (r <= 0) return false;
            done += r;
        }
        return true;
    }

    public void Dispose() => fs.Dispose();
}
