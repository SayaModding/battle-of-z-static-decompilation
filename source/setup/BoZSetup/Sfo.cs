using System.Buffers.Binary;
using System.Text;

namespace BoZSetup;

/// <summary>PARAM.SFO reader: key -> string or int.</summary>
public static class Sfo
{
    public static Dictionary<string, object> Read(string path) => Read(File.ReadAllBytes(path));

    public static Dictionary<string, object> Read(byte[] d)
    {
        var r = new Dictionary<string, object>();
        if (d.Length < 20 || d[0] != 0 || d[1] != (byte)'P' || d[2] != (byte)'S' || d[3] != (byte)'F') return r;
        int keys = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(8));
        int data = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(12));
        int n = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(16));
        for (int i = 0; i < n; i++)
        {
            int e = 20 + i * 16;
            int ko = BinaryPrimitives.ReadUInt16LittleEndian(d.AsSpan(e));
            int fmt = BinaryPrimitives.ReadUInt16LittleEndian(d.AsSpan(e + 2));
            int len = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(e + 4));
            int off = (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(e + 12));
            int ke = Array.IndexOf(d, (byte)0, keys + ko);
            string key = Encoding.ASCII.GetString(d, keys + ko, ke - keys - ko);
            r[key] = fmt == 0x0404
                ? (int)BinaryPrimitives.ReadUInt32LittleEndian(d.AsSpan(data + off))
                : Encoding.UTF8.GetString(d, data + off, len).TrimEnd('\0');
        }
        return r;
    }
}
