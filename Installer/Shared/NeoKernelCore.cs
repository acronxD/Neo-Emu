using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Principal;
using System.Text;
using System.Text.RegularExpressions;
using Microsoft.Win32;

namespace NeoKernel.Shared
{
    /// <summary>
    /// Trailer layout appended to the standalone NeoKernel_OS1_v3_Setup.exe package.
    /// Layout: [SfxStub][SetupUI.exe][Payload.zip][SystemImage.zip][56-byte NEOKPKG2 footer]
    /// </summary>
    public readonly record struct PackageLayout(
        long UiOffset, long UiLength,
        long PayloadOffset, long PayloadLength,
        long SysImgOffset, long SysImgLength)
    {
        public const string Magic = "NEOKPKG2";
        public const int FooterSize = 56; // 6 * int64 (48) + 8-byte ASCII magic

        public static bool TryRead(string packagePath, out PackageLayout layout)
        {
            layout = default;
            if (!File.Exists(packagePath)) return false;

            using var fs = new FileStream(packagePath, FileMode.Open, FileAccess.Read, FileShare.Read);
            if (fs.Length < FooterSize) return false;

            fs.Seek(-FooterSize, SeekOrigin.End);
            using var br = new BinaryReader(fs, Encoding.ASCII, leaveOpen: true);
            long uiOff = br.ReadInt64();
            long uiLen = br.ReadInt64();
            long payOff = br.ReadInt64();
            long payLen = br.ReadInt64();
            long sysOff = br.ReadInt64();
            long sysLen = br.ReadInt64();
            byte[] magicBytes = br.ReadBytes(8);
            if (Encoding.ASCII.GetString(magicBytes) != Magic) return false;

            if (uiOff < 0 || payOff < 0 || sysOff < 0 ||
                uiOff + uiLen > fs.Length ||
                payOff + payLen > fs.Length ||
                sysOff + sysLen > fs.Length)
                return false;

            layout = new PackageLayout(uiOff, uiLen, payOff, payLen, sysOff, sysLen);
            return true;
        }
    }

    /// <summary>
    /// Seekable read-only window over a parent FileStream so ZipArchive can stream
    /// directly out of NeoKernel_OS1_v3_Setup.exe without intermediate disk copies.
    /// </summary>
    public sealed class BoundedReadStream : Stream
    {
        private readonly Stream _inner;
        private readonly long _baseOffset;
        private readonly long _length;
        private long _position;

        public BoundedReadStream(Stream inner, long baseOffset, long length)
        {
            _inner = inner;
            _baseOffset = baseOffset;
            _length = length;
        }

        public override bool CanRead => true;
        public override bool CanSeek => true;
        public override bool CanWrite => false;
        public override long Length => _length;

        public override long Position
        {
            get => _position;
            set => Seek(value, SeekOrigin.Begin);
        }

        public override int Read(byte[] buffer, int offset, int count)
        {
            long remaining = _length - _position;
            if (remaining <= 0) return 0;
            int toRead = (int)Math.Min(count, remaining);
            _inner.Position = _baseOffset + _position;
            int read = _inner.Read(buffer, offset, toRead);
            _position += read;
            return read;
        }

        public override long Seek(long offset, SeekOrigin origin)
        {
            long target = origin switch
            {
                SeekOrigin.Begin => offset,
                SeekOrigin.Current => _position + offset,
                SeekOrigin.End => _length + offset,
                _ => throw new ArgumentOutOfRangeException(nameof(origin))
            };
            if (target < 0 || target > _length)
                throw new IOException("Seek outside bounded package region.");
            _position = target;
            return _position;
        }

        public override void Flush() { }
        public override void SetLength(long value) => throw new NotSupportedException();
        public override void Write(byte[] buffer, int offset, int count) => throw new NotSupportedException();
    }

    public sealed record PreflightReport(
        bool Is64BitOs,
        bool WhpxSupported,
        string HypervisorDetail,
        long TotalRamMb,
        string GpuHint);

    public static class SystemChecks
    {
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Auto)]
        private struct MEMORYSTATUSEX
        {
            public uint dwLength;
            public uint dwMemoryLoad;
            public ulong ullTotalPhys;
            public ulong ullAvailPhys;
            public ulong ullTotalPageFile;
            public ulong ullAvailPageFile;
            public ulong ullTotalVirtual;
            public ulong ullAvailVirtual;
            public ulong ullAvailExtendedVirtual;
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Auto, SetLastError = true)]
        private static extern bool GlobalMemoryStatusEx(ref MEMORYSTATUSEX lpBuffer);

        [DllImport("WinHvPlatform.dll", EntryPoint = "WHvGetCapability")]
        private static extern int WHvGetCapability(int capabilityCode, out int capabilityBuffer, uint bufferSizeInBytes, out uint writtenSize);

        public static bool IsAdministrator()
        {
            using var id = WindowsIdentity.GetCurrent();
            return new WindowsPrincipal(id).IsInRole(WindowsBuiltInRole.Administrator);
        }

        public static long GetFreeSpaceBytes(string path)
        {
            try
            {
                string root = Path.GetPathRoot(Path.GetFullPath(path)) ?? "C:\\";
                return new DriveInfo(root).AvailableFreeSpace;
            }
            catch { return 0; }
        }

        public static PreflightReport Inspect()
        {
            bool is64 = Environment.Is64BitOperatingSystem;
            long ramMb = 0;
            try
            {
                var ms = new MEMORYSTATUSEX { dwLength = (uint)Marshal.SizeOf<MEMORYSTATUSEX>() };
                if (GlobalMemoryStatusEx(ref ms))
                    ramMb = (long)(ms.ullTotalPhys / (1024UL * 1024UL));
            }
            catch { }

            bool whpx = false;
            string hvDetail = "Windows Hypervisor Platform not detected (enable in Windows Features for max speed)";
            try
            {
                if (WHvGetCapability(0, out int present, 4, out _) == 0 && present != 0)
                {
                    whpx = true;
                    hvDetail = "Windows Hypervisor Platform (WHPX) active & ready";
                }
            }
            catch (DllNotFoundException)
            {
                hvDetail = "WinHvPlatform.dll absent (enable 'Windows Hypervisor Platform' in Optional Features)";
            }
            catch { }

            string gpu = "Host GPU Vulkan / OpenGL Acceleration";
            try
            {
                using var key = Registry.LocalMachine.OpenSubKey(@"HARDWARE\DEVICEMAP\VIDEO");
                if (key != null)
                    gpu = "Hardware Host GPU Ready (Vulkan + ANGLE)";
            }
            catch { }

            return new PreflightReport(is64, whpx, hvDetail, ramMb, gpu);
        }
    }

    public static class AppConstants
    {
        public const string ProductName = "NEO RK.14";
        public const string DisplayName = "NEO RK.14";
        public const string Publisher = "NEO RK.14";
        public const string Version = "3.1.0";
        public const string AndroidLabel = "Android 14";
        public const string AvdId = "OS1_14";
        public const string UninstallRegKey = @"Software\Microsoft\Windows\CurrentVersion\Uninstall\NeoKernelOS1";
        public const string PlaceholderRepo = "YOUR_USERNAME/NEO-RK14";

        public static string DefaultGitHubRepo =>
            GetAssemblyMetadata("GitHubRepo") ?? PlaceholderRepo;

        public static string DefaultReleaseTag =>
            GetAssemblyMetadata("ReleaseTag") ?? "latest";

        public static bool IsPlaceholderRepo(string? repo) =>
            string.IsNullOrWhiteSpace(repo) ||
            repo.Contains("YOUR_USERNAME", StringComparison.OrdinalIgnoreCase) ||
            !repo.Contains('/');

        public static string BuildManifestUrl(string repo, string? tag = null)
        {
            string cleanRepo = repo.Trim().Trim('/');
            if (string.IsNullOrWhiteSpace(tag) || tag.Equals("latest", StringComparison.OrdinalIgnoreCase))
                return $"https://github.com/{cleanRepo}/releases/latest/download/manifest.json";
            return $"https://github.com/{cleanRepo}/releases/download/{tag.Trim()}/manifest.json";
        }

        private static string? GetAssemblyMetadata(string key)
        {
            var attrs = Assembly.GetEntryAssembly()?.GetCustomAttributes<AssemblyMetadataAttribute>();
            if (attrs == null) return null;
            foreach (var a in attrs)
            {
                if (string.Equals(a.Key, key, StringComparison.OrdinalIgnoreCase) && !string.IsNullOrWhiteSpace(a.Value))
                    return a.Value.Trim();
            }
            return null;
        }

        public static string DefaultInstallDir() =>
            SystemChecks.IsAdministrator()
                ? Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "NEO RK.14")
                : Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "NEO RK.14");
    }

    public static class AvdManager
    {
        public static string AvdRoot(string installDir) => Path.Combine(installDir, "avd");
        public static string AvdDir(string installDir) => Path.Combine(installDir, "avd", $"{AppConstants.AvdId}.avd");
        public static string AvdIni(string installDir) => Path.Combine(installDir, "avd", $"{AppConstants.AvdId}.ini");

        public static void WriteAvdMetadataAndPreset(string installDir, bool landscapeGaming, int cpuCores = 6, int ramMb = 6144)
        {
            string avdDir = AvdDir(installDir);
            Directory.CreateDirectory(avdDir);

            string iniContent =
                "avd.ini.encoding=UTF-8\r\n" +
                $"path={avdDir}\r\n" +
                $"path.rel=avd\\{AppConstants.AvdId}.avd\r\n" +
                "target=android-34\r\n";
            File.WriteAllText(AvdIni(installDir), iniContent, new UTF8Encoding(false));

            string presetFile = Path.Combine(avdDir, landscapeGaming ? "config.ini.landscape_gaming" : "config.ini.portrait_backup");
            string configFile = Path.Combine(avdDir, "config.ini");
            if (File.Exists(presetFile))
                File.Copy(presetFile, configFile, overwrite: true);

            UpdateHardwareTuning(installDir, cpuCores, ramMb, landscapeGaming);
        }

        public static void UpdateHardwareTuning(string installDir, int cpuCores, int ramMb, bool? landscapeGaming = null)
        {
            string avdDir = AvdDir(installDir);
            foreach (string name in new[] { "config.ini", "config.ini.landscape_gaming", "config.ini.portrait_backup" })
            {
                string p = Path.Combine(avdDir, name);
                if (!File.Exists(p)) continue;
                var lines = File.ReadAllLines(p).ToList();
                SetIniKey(lines, "hw.cpu.ncore", cpuCores.ToString());
                SetIniKey(lines, "hw.ramSize", ramMb.ToString());
                SetIniKey(lines, "hw.gltransport", "asg");
                if (name == "config.ini" && landscapeGaming.HasValue)
                {
                    bool land = landscapeGaming.Value;
                    string src = Path.Combine(avdDir, land ? "config.ini.landscape_gaming" : "config.ini.portrait_backup");
                    if (File.Exists(src))
                    {
                        var srcLines = File.ReadAllLines(src).ToList();
                        SetIniKey(srcLines, "hw.cpu.ncore", cpuCores.ToString());
                        SetIniKey(srcLines, "hw.ramSize", ramMb.ToString());
                        SetIniKey(srcLines, "hw.gltransport", "asg");
                        File.WriteAllLines(p, srcLines, new UTF8Encoding(false));
                        continue;
                    }
                }
                File.WriteAllLines(p, lines, new UTF8Encoding(false));
            }

            if (landscapeGaming.HasValue)
            {
                SyncKeymapperOrientation(installDir, landscapeGaming.Value);
                try { File.Delete(Path.Combine(avdDir, "hardware-qemu.ini")); } catch { }
            }
        }

        public static void EnsureGamingConfig(string installDir)
        {
            string avdDir = AvdDir(installDir);
            foreach (string name in new[] { "config.ini", "config.ini.landscape_gaming", "config.ini.portrait_backup" })
            {
                string p = Path.Combine(avdDir, name);
                if (!File.Exists(p)) continue;
                try
                {
                    var lines = File.ReadAllLines(p).ToList();
                    bool hasAsg = lines.Any(l => l.Equals("hw.gltransport=asg", StringComparison.OrdinalIgnoreCase));
                    if (!hasAsg)
                    {
                        SetIniKey(lines, "hw.gltransport", "asg");
                        File.WriteAllLines(p, lines, new UTF8Encoding(false));
                    }
                }
                catch { }
            }
        }

        public static (bool IsLandscape, int Cores, int RamMb) ReadCurrentProfile(string installDir)
        {
            string cfg = Path.Combine(AvdDir(installDir), "config.ini");
            if (!File.Exists(cfg)) return (true, 6, 6144);
            bool land = true;
            int cores = 6, ram = 6144;
            foreach (string line in File.ReadAllLines(cfg))
            {
                if (line.StartsWith("hw.initialOrientation=", StringComparison.OrdinalIgnoreCase))
                    land = line.Split('=', 2)[1].Trim().Equals("Landscape", StringComparison.OrdinalIgnoreCase);
                else if (line.StartsWith("hw.cpu.ncore=", StringComparison.OrdinalIgnoreCase))
                    int.TryParse(line.Split('=', 2)[1].Trim(), out cores);
                else if (line.StartsWith("hw.ramSize=", StringComparison.OrdinalIgnoreCase))
                    int.TryParse(line.Split('=', 2)[1].Trim(), out ram);
            }
            return (land, cores > 0 ? cores : 6, ram >= 2048 ? ram : 6144);
        }

        private static void SetIniKey(List<string> lines, string key, string value)
        {
            string prefix = key + "=";
            for (int i = 0; i < lines.Count; i++)
            {
                if (lines[i].StartsWith(prefix, StringComparison.OrdinalIgnoreCase))
                {
                    lines[i] = prefix + value;
                    return;
                }
            }
            lines.Add(prefix + value);
        }

        public static void SyncKeymapperOrientation(string installDir, bool landscapeGaming)
        {
            string profDir = Path.Combine(installDir, "emulator", "profiles");
            if (!Directory.Exists(profDir)) return;
            string orient = landscapeGaming ? "native" : "landscape_ccw";
            foreach (string json in Directory.GetFiles(profDir, "*.json"))
            {
                try
                {
                    string txt = File.ReadAllText(json);
                    string updated = Regex.Replace(txt, "\"orientation\"\\s*:\\s*\"[^\"]+\"", $"\"orientation\": \"{orient}\"");
                    File.WriteAllText(json, updated, new UTF8Encoding(false));
                }
                catch { }
            }
        }
    }

    public static class ShortcutAndRegistry
    {
        [ComImport, Guid("00021401-0000-0000-C000-000000000046")]
        private class ShellLink { }

        [ComImport, InterfaceType(ComInterfaceType.InterfaceIsIUnknown), Guid("000214F9-0000-0000-C000-000000000046")]
        private interface IShellLinkW
        {
            void GetPath([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszFile, int cchMaxPath, IntPtr pfd, int fFlags);
            void GetIDList(out IntPtr ppidl);
            void SetIDList(IntPtr pidl);
            void GetDescription([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszName, int cchMaxName);
            void SetDescription([MarshalAs(UnmanagedType.LPWStr)] string pszName);
            void GetWorkingDirectory([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszDir, int cchMaxPath);
            void SetWorkingDirectory([MarshalAs(UnmanagedType.LPWStr)] string pszDir);
            void GetArguments([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszArgs, int cchMaxPath);
            void SetArguments([MarshalAs(UnmanagedType.LPWStr)] string pszArgs);
            void GetHotkey(out short pwHotkey);
            void SetHotkey(short wHotkey);
            void GetShowCmd(out int piShowCmd);
            void SetShowCmd(int iShowCmd);
            void GetIconLocation([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder pszIconPath, int cchIconPath, out int piIcon);
            void SetIconLocation([MarshalAs(UnmanagedType.LPWStr)] string pszIconPath, int iIcon);
            void SetRelativePath([MarshalAs(UnmanagedType.LPWStr)] string pszPathRel, int dwReserved);
            void Resolve(IntPtr hwnd, int fFlags);
            void SetPath([MarshalAs(UnmanagedType.LPWStr)] string pszFile);
        }

        public static void CreateShortcut(string shortcutPath, string targetExe, string args, string workingDir, string iconPath, string description)
        {
            void CreateCore()
            {
                Directory.CreateDirectory(Path.GetDirectoryName(shortcutPath)!);
                try { if (File.Exists(shortcutPath)) File.Delete(shortcutPath); } catch { }

                var link = (IShellLinkW)new ShellLink();
                link.SetPath(targetExe);
                if (!string.IsNullOrEmpty(args)) link.SetArguments(args);
                link.SetWorkingDirectory(workingDir);
                if (File.Exists(iconPath)) link.SetIconLocation(iconPath, 0);
                link.SetDescription(description);
                ((System.Runtime.InteropServices.ComTypes.IPersistFile)link).Save(shortcutPath, true);
            }

            if (System.Threading.Thread.CurrentThread.GetApartmentState() == System.Threading.ApartmentState.STA)
            {
                CreateCore();
                return;
            }

            Exception? threadEx = null;
            var sta = new System.Threading.Thread(() =>
            {
                try { CreateCore(); }
                catch (Exception ex) { threadEx = ex; }
            });
            sta.SetApartmentState(System.Threading.ApartmentState.STA);
            sta.Start();
            sta.Join();
            if (threadEx != null)
                throw new IOException($"Could not create shortcut '{shortcutPath}': {threadEx.Message}", threadEx);
        }

        public static string DesktopShortcutPath() =>
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), $"{AppConstants.ProductName}.lnk");

        public static string StartMenuFolder() =>
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.StartMenu), "Programs", AppConstants.ProductName);

        public static void RegisterUninstall(string installDir, long estimatedSizeKb, bool machineWide)
        {
            string launcherExe = Path.Combine(installDir, "NeoKernel.exe");
            string iconPath = Path.Combine(installDir, "assets", "logo.ico");
            RegistryKey root = machineWide ? Registry.LocalMachine : Registry.CurrentUser;
            using var key = root.CreateSubKey(AppConstants.UninstallRegKey);
            key.SetValue("DisplayName", AppConstants.DisplayName, RegistryValueKind.String);
            key.SetValue("DisplayVersion", AppConstants.Version, RegistryValueKind.String);
            key.SetValue("Publisher", AppConstants.Publisher, RegistryValueKind.String);
            key.SetValue("InstallLocation", installDir, RegistryValueKind.String);
            key.SetValue("DisplayIcon", File.Exists(iconPath) ? iconPath : launcherExe, RegistryValueKind.String);
            key.SetValue("UninstallString", $"\"{launcherExe}\" --uninstall", RegistryValueKind.String);
            key.SetValue("QuietUninstallString", $"\"{launcherExe}\" --uninstall --silent", RegistryValueKind.String);
            key.SetValue("NoModify", 1, RegistryValueKind.DWord);
            key.SetValue("NoRepair", 1, RegistryValueKind.DWord);
            key.SetValue("EstimatedSize", (int)Math.Min(int.MaxValue, estimatedSizeKb), RegistryValueKind.DWord);
        }

        public static void UnregisterUninstall()
        {
            try { Registry.CurrentUser.DeleteSubKeyTree(AppConstants.UninstallRegKey, false); } catch { }
            try { Registry.LocalMachine.DeleteSubKeyTree(AppConstants.UninstallRegKey, false); } catch { }
        }

        public static void RemoveShortcuts()
        {
            try { File.Delete(DesktopShortcutPath()); } catch { }
            try { File.Delete(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), "NeoKernel OS-1.lnk")); } catch { }
            foreach (string name in new[] { AppConstants.ProductName, "NeoKernel OS-1" })
            {
                try
                {
                    string sm = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.StartMenu), "Programs", name);
                    if (Directory.Exists(sm)) Directory.Delete(sm, true);
                }
                catch { }
            }
        }
    }

    public static class EmulatorControl
    {
        public static bool IsEmulatorRunning() =>
            Process.GetProcessesByName("neo-emulator").Length > 0 ||
            Process.GetProcessesByName("qemu-system-x86_64").Length > 0 ||
            Process.GetProcessesByName("emulator").Length > 0;

        public static bool IsKeymapperRunning() =>
            Process.GetProcessesByName("os1_keymapper").Length > 0;

        public static void LaunchEmulator(string installDir, bool alsoStartKeymapper)
        {
            if (IsEmulatorRunning()) return;

            string sdkRoot = Path.Combine(installDir, "sdk");
            string avdHome = Path.Combine(installDir, "avd");
            string emuExe = Path.Combine(installDir, "emulator", "emulator.exe");
            string kernel = Path.Combine(sdkRoot, "system-images", "android-34", "os1_custom", "x86_64", "kernel-ranchu");
            AvdManager.EnsureGamingConfig(installDir);
            string hwQemu = Path.Combine(avdHome, $"{AppConstants.AvdId}.avd", "hardware-qemu.ini");
            try { if (File.Exists(hwQemu)) File.Delete(hwQemu); } catch { }

            var psi = new ProcessStartInfo
            {
                FileName = emuExe,
                Arguments = $"-avd {AppConstants.AvdId} -kernel \"{kernel}\" -gpu host -feature -GLPipeChecksum -no-metrics -no-snapshot-load -no-snapshot-save -wifi-user-mode-options \"net=192.168.1.0/24,dhcpstart=192.168.1.16\"",
                WorkingDirectory = Path.Combine(installDir, "emulator"),
                UseShellExecute = false,
                CreateNoWindow = true,
            };
            psi.EnvironmentVariables["ANDROID_SDK_ROOT"] = sdkRoot;
            psi.EnvironmentVariables["ANDROID_AVD_HOME"] = avdHome;
            psi.EnvironmentVariables["ANDROID_EMU_SENSOR_NOISE"] = "1";
            psi.EnvironmentVariables["__GL_SYNC_TO_VBLANK"] = "0";
            psi.EnvironmentVariables["__GL_YIELD"] = "NOTHING";

            Process.Start(psi);

            // Elevate emulator worker priority once spawned
            System.Threading.Tasks.Task.Run(async () =>
            {
                for (int i = 0; i < 40; i++)
                {
                    await System.Threading.Tasks.Task.Delay(400);
                    var procs = Process.GetProcessesByName("neo-emulator")
                        .Concat(Process.GetProcessesByName("qemu-system-x86_64"))
                        .ToArray();
                    if (procs.Length > 0)
                    {
                        foreach (var q in procs)
                        {
                            try { q.PriorityClass = ProcessPriorityClass.High; } catch { }
                        }
                        break;
                    }
                }
            });

            if (alsoStartKeymapper)
                LaunchKeymapper(installDir);

            // Detached one-time first-boot KernelSU + 120Hz display + default wallpaper provisioner
            string ksuMarker = Path.Combine(AvdManager.AvdDir(installDir), ".ksu_v331_ready");
            string perfMarker = Path.Combine(AvdManager.AvdDir(installDir), ".perf_120hz_ready");
            string wpMarker = Path.Combine(AvdManager.AvdDir(installDir), ".wp_neork14_ready");
            string launcherExe = Path.Combine(installDir, "NeoKernel.exe");
            if ((!File.Exists(ksuMarker) || !File.Exists(perfMarker) || !File.Exists(wpMarker)) && File.Exists(launcherExe))
            {
                try
                {
                    Process.Start(new ProcessStartInfo
                    {
                        FileName = launcherExe,
                        Arguments = "--provision-ksu",
                        WorkingDirectory = installDir,
                        UseShellExecute = false,
                        CreateNoWindow = true,
                    });
                }
                catch { }
            }
        }

        private static (int ExitCode, string Output) RunAdb(string adbExe, string args, int timeoutMs = 30000)
        {
            try
            {
                using var p = Process.Start(new ProcessStartInfo
                {
                    FileName = adbExe,
                    Arguments = args,
                    UseShellExecute = false,
                    RedirectStandardOutput = true,
                    RedirectStandardError = true,
                    CreateNoWindow = true,
                });
                if (p == null) return (-1, "");
                var outTask = p.StandardOutput.ReadToEndAsync();
                var errTask = p.StandardError.ReadToEndAsync();
                if (!p.WaitForExit(timeoutMs))
                {
                    try { p.Kill(entireProcessTree: true); } catch { }
                    return (-2, "timeout");
                }
                // Guard against background adb server daemon inheriting stdout/stderr pipe handles
                System.Threading.Tasks.Task.WhenAll(outTask, errTask).Wait(2000);
                string stdout = outTask.IsCompleted ? outTask.Result : "";
                string stderr = errTask.IsCompleted ? errTask.Result : "";
                return (p.ExitCode, stdout + "\n" + stderr);
            }
            catch (Exception ex)
            {
                return (-1, ex.Message);
            }
        }

        public static void EnsureKernelSuProvisioned(string installDir)
        {
            try
            {
                string avdDir = AvdManager.AvdDir(installDir);
                string marker = Path.Combine(avdDir, ".ksu_v331_ready");
                string perfMarker = Path.Combine(avdDir, ".perf_120hz_ready");
                string wpMarker = Path.Combine(avdDir, ".wp_neork14_ready");
                bool needKsu = !File.Exists(marker);
                bool needPerf = !File.Exists(perfMarker);
                bool needWp = !File.Exists(wpMarker);
                if (!needKsu && !needPerf && !needWp) return;

                string adb = Path.Combine(installDir, "sdk", "platform-tools", "adb.exe");
                string ksuApk = Path.Combine(installDir, "assets", "KernelSU_v3.3.1.apk");
                string wpAsset = Path.Combine(installDir, "assets", "default_wallpaper.jpg");
                if (!File.Exists(adb)) return;

                // Start adb daemon WITHOUT redirected pipes so it never inherits stdout/stderr handles
                try
                {
                    using var startSrv = Process.Start(new ProcessStartInfo
                    {
                        FileName = adb,
                        Arguments = "start-server",
                        UseShellExecute = false,
                        CreateNoWindow = true,
                    });
                    startSrv?.WaitForExit(10000);
                }
                catch { }

                // Wait for emulator boot_completed=1 (up to ~3 minutes on slow cold first boot)
                bool booted = false;
                for (int i = 0; i < 90; i++)
                {
                    if (!IsEmulatorRunning()) return;
                    var (_, bc) = RunAdb(adb, "shell getprop sys.boot_completed", 4000);
                    if (bc.Trim() == "1")
                    {
                        booted = true;
                        break;
                    }
                    System.Threading.Thread.Sleep(2000);
                }
                if (!booted) return;

                // Unlock full 120Hz render refresh rate and lock landscape tablet to ROTATION_0
                // so games requesting REVERSE_LANDSCAPE never flip to ROTATION_180 and invert keymapper touches.
                if (needPerf)
                {
                    bool isLandscape = AvdManager.ReadCurrentProfile(installDir).IsLandscape;
                    string perfCmd = isLandscape
                        ? "settings put system peak_refresh_rate 120.0; settings put system min_refresh_rate 120.0; settings put system accelerometer_rotation 0; settings put system user_rotation 0; wm user-rotation lock 0; wm fixed-to-user-rotation enabled"
                        : "settings put system peak_refresh_rate 120.0; settings put system min_refresh_rate 120.0";
                    var (rcPerf, _) = RunAdb(adb, $"shell \"{perfCmd}\"", 10000);
                    if (rcPerf == 0)
                    {
                        try { File.WriteAllText(perfMarker, "120hz_rot0\r\n"); } catch { }
                    }
                }

                bool doKsu = needKsu && File.Exists(ksuApk);
                bool doWp = needWp && File.Exists(wpAsset);
                if (!doKsu && !doWp) return;

                if (doKsu)
                {
                    // Ensure KernelSU Manager is installed under /data/app so throne_tracker assigns manager_uid
                    var (_, pmOut) = RunAdb(adb, "shell pm path me.weishu.kernelsu", 10000);
                    if (!pmOut.Contains("/data/app/", StringComparison.Ordinal))
                    {
                        var (rcInst, _) = RunAdb(adb, $"install -r -d \"{ksuApk}\"", 60000);
                        if (rcInst != 0) doKsu = false;
                        else System.Threading.Thread.Sleep(1500);
                    }
                }

                if (doWp)
                {
                    var (rcPush, _) = RunAdb(adb, $"push \"{wpAsset}\" /data/local/tmp/neork14_wp.jpg", 20000);
                    if (rcPush != 0) doWp = false;
                }

                if (!doKsu && !doWp) return;

                // Elevate ADB once for both KernelSU ksud install and system default wallpaper provisioning
                RunAdb(adb, "root", 15000);
                System.Threading.Thread.Sleep(1800);
                RunAdb(adb, "wait-for-device", 20000);

                if (doKsu)
                {
                    // Zero inner double-quotes so Windows CommandLineToArgvW passes cleanly to mksh
                    string provisionCmd =
                        "P=$(pm path me.weishu.kernelsu | sed s/^package://); " +
                        "D=$(dirname $P); " +
                        "if [ -f $D/lib/x86_64/libksud.so ]; then " +
                        "mkdir -p /data/adb && " +
                        "cp -f $D/lib/x86_64/libksud.so /data/adb/ksud && " +
                        "chmod 755 /data/adb/ksud && " +
                        "/data/adb/ksud install && " +
                        "/data/adb/ksud boot-completed; " +
                        "am force-stop me.weishu.kernelsu; " +
                        "if [ -x /data/adb/ksud ] && [ -x /data/adb/ksu/bin/busybox ]; then echo KSU_PROVISION_OK; fi; " +
                        "fi";

                    var (_, provOut) = RunAdb(adb, $"shell \"{provisionCmd}\"", 60000);
                    if (provOut.Contains("KSU_PROVISION_OK", StringComparison.Ordinal))
                    {
                        try { File.WriteAllText(marker, "v3.3.1\r\n"); } catch { }
                    }
                }

                if (doWp)
                {
                    int wpW = 1920, wpH = 1080;
                    if (TryReadImageDimensions(wpAsset, out int detectedW, out int detectedH) &&
                        detectedW >= 320 && detectedH >= 320 && detectedW <= 8192 && detectedH <= 8192)
                    {
                        wpW = detectedW;
                        wpH = detectedH;
                    }

                    // Write default wallpaper + dynamic ABX metadata (supports 1080p/2K/4K JPG/PNG), fix SELinux contexts, and refresh SystemUI
                    string wpCmd =
                        "if [ -f /data/local/tmp/neork14_wp.jpg ]; then " +
                        "cp -f /data/local/tmp/neork14_wp.jpg /data/system/users/0/wallpaper && " +
                        "cp -f /data/local/tmp/neork14_wp.jpg /data/system/users/0/wallpaper_orig && " +
                        $"/system/bin/printf '<wp id=\\0473\\047 supportsMultiCrop=\\047false\\047 width=\\047{wpW}\\047 height=\\047{wpH}\\047 cropLeft=\\0470\\047 cropTop=\\0470\\047 cropRight=\\047{wpW}\\047 cropBottom=\\047{wpH}\\047 dimAmount=\\0470.0\\047 bindSource=\\047UNKNOWN\\047 name=\\047neork14_default\\047 backup=\\047true\\047 />\\n' > /data/local/tmp/wp.xml && " +
                        "xml2abx /data/local/tmp/wp.xml /data/system/users/0/wallpaper_info.xml && " +
                        "chown system:system /data/system/users/0/wallpaper /data/system/users/0/wallpaper_orig /data/system/users/0/wallpaper_info.xml && " +
                        "chmod 600 /data/system/users/0/wallpaper /data/system/users/0/wallpaper_orig /data/system/users/0/wallpaper_info.xml && " +
                        "restorecon /data/system/users/0/wallpaper /data/system/users/0/wallpaper_orig /data/system/users/0/wallpaper_info.xml && " +
                        "rm -f /data/local/tmp/neork14_wp.jpg /data/local/tmp/wp.xml && " +
                        "killall com.android.systemui 2>/dev/null; " +
                        "if [ -f /data/system/users/0/wallpaper ]; then echo WP_PROVISION_OK; fi; " +
                        "fi";

                    var (_, wpOut) = RunAdb(adb, $"shell \"{wpCmd}\"", 30000);
                    if (wpOut.Contains("WP_PROVISION_OK", StringComparison.Ordinal))
                    {
                        try { File.WriteAllText(wpMarker, "neork14\r\n"); } catch { }
                    }
                }

                // Restore standard non-root ADB shell state
                RunAdb(adb, "unroot", 10000);
            }
            catch { }
        }

        public static bool TryReadImageDimensions(string filePath, out int width, out int height)
        {
            width = 0;
            height = 0;
            try
            {
                if (!File.Exists(filePath)) return false;
                using var fs = new FileStream(filePath, FileMode.Open, FileAccess.Read, FileShare.Read);
                byte[] hdr = new byte[32];
                int n = fs.Read(hdr, 0, hdr.Length);
                if (n < 24) return false;

                // PNG: 89 50 4E 47 0D 0A 1A 0A, IHDR width@16, height@20 (big-endian)
                if (hdr[0] == 0x89 && hdr[1] == 0x50 && hdr[2] == 0x4E && hdr[3] == 0x47 &&
                    hdr[12] == (byte)'I' && hdr[13] == (byte)'H' && hdr[14] == (byte)'D' && hdr[15] == (byte)'R')
                {
                    width = (hdr[16] << 24) | (hdr[17] << 16) | (hdr[18] << 8) | hdr[19];
                    height = (hdr[20] << 24) | (hdr[21] << 16) | (hdr[22] << 8) | hdr[23];
                    return width > 0 && height > 0;
                }

                // WebP: RIFF....WEBP
                if (n >= 30 && hdr[0] == (byte)'R' && hdr[1] == (byte)'I' && hdr[2] == (byte)'F' && hdr[3] == (byte)'F' &&
                    hdr[8] == (byte)'W' && hdr[9] == (byte)'E' && hdr[10] == (byte)'B' && hdr[11] == (byte)'P')
                {
                    if (hdr[12] == (byte)'V' && hdr[13] == (byte)'P' && hdr[14] == (byte)'8' && hdr[15] == (byte)'X')
                    {
                        width = 1 + (hdr[24] | (hdr[25] << 8) | (hdr[26] << 16));
                        height = 1 + (hdr[27] | (hdr[28] << 8) | (hdr[29] << 16));
                        return width > 0 && height > 0;
                    }
                    if (hdr[12] == (byte)'V' && hdr[13] == (byte)'P' && hdr[14] == (byte)'8' && hdr[15] == (byte)' ')
                    {
                        width = (hdr[26] | (hdr[27] << 8)) & 0x3FFF;
                        height = (hdr[28] | (hdr[29] << 8)) & 0x3FFF;
                        return width > 0 && height > 0;
                    }
                    if (hdr[12] == (byte)'V' && hdr[13] == (byte)'P' && hdr[14] == (byte)'8' && hdr[15] == (byte)'L')
                    {
                        int bits = hdr[21] | (hdr[22] << 8) | (hdr[23] << 16) | (hdr[24] << 24);
                        width = (bits & 0x3FFF) + 1;
                        height = ((bits >> 14) & 0x3FFF) + 1;
                        return width > 0 && height > 0;
                    }
                }

                // JPEG: FF D8 ... scan segments for SOF0..SOF3 / SOF5..SOF7 / SOF9..SOF11 / SOF13..SOF15
                if (hdr[0] == 0xFF && hdr[1] == 0xD8)
                {
                    fs.Position = 2;
                    while (fs.Position < fs.Length)
                    {
                        int b = fs.ReadByte();
                        if (b == -1) break;
                        if (b != 0xFF) continue;

                        int marker;
                        do { marker = fs.ReadByte(); } while (marker == 0xFF);
                        if (marker == -1 || marker == 0xD9 || marker == 0xDA) break;
                        if (marker >= 0xD0 && marker <= 0xD8 || marker == 0x01) continue;

                        int lenHi = fs.ReadByte();
                        int lenLo = fs.ReadByte();
                        if (lenHi < 0 || lenLo < 0) break;
                        int segLen = (lenHi << 8) | lenLo;
                        if (segLen < 2) break;

                        bool isSof = (marker >= 0xC0 && marker <= 0xCF) &&
                                     marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
                        if (isSof && segLen >= 7)
                        {
                            byte[] sof = new byte[5];
                            if (fs.Read(sof, 0, 5) == 5)
                            {
                                height = (sof[1] << 8) | sof[2];
                                width = (sof[3] << 8) | sof[4];
                                return width > 0 && height > 0;
                            }
                            break;
                        }

                        fs.Seek(segLen - 2, SeekOrigin.Current);
                    }
                }
            }
            catch { }
            return false;
        }

        public static void LaunchKeymapper(string installDir)
        {
            if (IsKeymapperRunning()) return;
            string kmExe = Path.Combine(installDir, "emulator", "os1_keymapper.exe");
            if (!File.Exists(kmExe)) return;
            Process.Start(new ProcessStartInfo
            {
                FileName = kmExe,
                Arguments = "--silent",
                WorkingDirectory = Path.Combine(installDir, "emulator"),
                UseShellExecute = false,
                CreateNoWindow = true,
            });
        }

        public static void StopAllCleanly(string installDir)
        {
            string adb = Path.Combine(installDir, "sdk", "platform-tools", "adb.exe");
            if (File.Exists(adb) && IsEmulatorRunning())
            {
                try
                {
                    var syncProc = Process.Start(new ProcessStartInfo
                    {
                        FileName = adb,
                        Arguments = "shell \"sync; reboot -p\"",
                        UseShellExecute = false,
                        CreateNoWindow = true
                    });
                    syncProc?.WaitForExit(3000);
                }
                catch { }
            }

            for (int i = 0; i < 16; i++)
            {
                if (!IsEmulatorRunning()) break;
                System.Threading.Thread.Sleep(400);
            }

            foreach (string procName in new[] { "os1_keymapper", "neo-emulator", "qemu-system-x86_64", "emulator", "netsimd", "crashpad_handler", "adb" })
            {
                foreach (var proc in Process.GetProcessesByName(procName))
                {
                    try { proc.Kill(entireProcessTree: true); proc.WaitForExit(1000); } catch { }
                }
            }
        }
    }
}
