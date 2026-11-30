using System.Diagnostics;
using System.Text;
using System.Text.Json;
using RpfPreview.Core;

internal static class BcpackExport
{
    internal static string FileName(TtpfTextureInfo t) =>
        $"{t.Index:D6}_{Util.Safe(Path.GetFileNameWithoutExtension(t.Name))}.dds";

    // One interpreter and one mapped pool for all incomplete BCPack chains.
    // An absent index retains the native path, null means a full DDS, and a string is a decode error.
    internal static Dictionary<int, string?> Run(TtpfInfo pool, string outDir, string? history)
    {
        var candidates = pool.Textures.Where(t => t.VirtualOffset != 0
            && (t.DxgiFormat is 71 or 72 or 77 or 78 or 80 or 81 or 83 or 84 or 95 or 96 or 98 or 99)
            && (!t.CanExtract || t.PartialMips)).ToDictionary(t => t.Index, FileName);
        if (candidates.Count == 0) return new();

        string python = Environment.GetEnvironmentVariable("RECITY_PYTHON")
            ?? (OperatingSystem.IsWindows() ? "python" : "python3");
        var start = new ProcessStartInfo(python)
        {
            UseShellExecute = false, RedirectStandardInput = true, RedirectStandardOutput = true,
            StandardInputEncoding = new UTF8Encoding(false), StandardOutputEncoding = Encoding.UTF8
        };
        foreach (string arg in new[] { "-I", "-B", "-X", "utf8", Path.Combine(AppContext.BaseDirectory,
                     "bcpack", "ttpf_mips.py"), "rpf9dump", pool.SourcePath, outDir })
            start.ArgumentList.Add(arg);
        if (history is not null)
        {
            start.ArgumentList.Add("--history");
            start.ArgumentList.Add(history);
        }

        using var child = Process.Start(start) ?? throw new IOException("Could not start the BCPack decoder.");
        using (var input = child.StandardInput)
            input.Write(JsonSerializer.Serialize(candidates));
        string results = child.StandardOutput.ReadToEnd();
        child.WaitForExit();
        if (child.ExitCode != 0)
            throw new IOException($"BCPack decoder exited with {child.ExitCode}. Check RECITY_PYTHON and the bundled scripts.");
        return JsonSerializer.Deserialize<Dictionary<int, string?>>(results)
            ?? throw new InvalidDataException("The BCPack decoder returned no result.");
    }
}
