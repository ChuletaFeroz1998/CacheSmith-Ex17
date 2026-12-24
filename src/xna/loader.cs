// Loads DXVK's d3d9.dll of the game's folder before XNA starts. XNA is in a folder of Windows and asks for "d3d9.dll" by name:
// Windows looks next to XNA and in its own folders, never next to the game, but gives the one that is already loaded, if any.
// The game's .exe.config names this class as the manager of its domain, so that .NET runs it before the game's first line.
using System;
using System.IO;
using System.Runtime.InteropServices;
public sealed class ShaderWarmXna : AppDomainManager {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern IntPtr LoadLibraryW(string path);
    public override void InitializeNewDomain(AppDomainSetup info) {
        try {
            string own = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "d3d9.dll");
            if (AppDomain.CurrentDomain.IsDefaultAppDomain() && File.Exists(own)) LoadLibraryW(own);
        } catch (Exception) { }  // without it the game runs on DirectX 9, as always
    }
}
