using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using Microsoft.Win32;
using NeoKernel.Shared;

namespace NeoKernel.Setup
{
    public partial class InstallerWindow : Window
    {
        private readonly string _packagePath;
        private readonly bool _isOnlineMode;
        private readonly string _manifestUrl;
        private readonly bool _silent;
        private readonly bool _noLaunch;

        private bool _isInstalling;
        private bool _is64BitOk = true;
        private bool _whpxSupported = true;
        private double _requiredGb = 4.5;
        private string _finalInstallDir = "";
        private ReleaseManifest? _cachedManifest;
        private CancellationTokenSource? _installCts;
        private DateTime _lastUiTick = DateTime.MinValue;

        public InstallerWindow(
            string packagePath,
            bool isOnlineMode,
            string manifestUrl,
            string initialDir,
            bool silent,
            bool noLaunch,
            bool forcePortrait)
        {
            InitializeComponent();
            _packagePath = packagePath;
            _isOnlineMode = isOnlineMode;
            _manifestUrl = manifestUrl;
            _silent = silent;
            _noLaunch = noLaunch;

            TitleVersionBadge.Text = $"v{AppConstants.Version}";
            HeroNameTxt.Text = AppConstants.ProductName;
            HeroSubTxt.Text = $"{AppConstants.AndroidLabel} Emulator · Version {AppConstants.Version}";
            FooterVersionTxt.Text = $"{AppConstants.ProductName} · v{AppConstants.Version}";

            if (_isOnlineMode)
            {
                ModeBadgeTxt.Text = "Online Setup";
                InstallBtn.Content = "Download & Install";
                FooterStatusTxt.Text = "Downloads latest package from GitHub";
                Step1Txt.Text = "1. Download";
                Step2Txt.Text = "2. Install";
                Step3Txt.Text = "3. Setup";
            }
            else
            {
                ModeBadgeTxt.Text = "Offline Setup";
                InstallBtn.Content = "Install";
                FooterStatusTxt.Text = "Offline Installer";
                Step1Pill.Visibility = Visibility.Collapsed;
                Step2Txt.Text = "1. Install";
                Step3Txt.Text = "2. Setup";
            }

            if (forcePortrait)
                OptLandscape.IsChecked = false;

            InstallPathBox.Text = initialDir;
            RunQuietSystemChecks();

            if (_isOnlineMode && !_silent)
                Loaded += async (_, _) => await PeekOnlineManifestAsync();

            if (_silent)
            {
                WindowState = WindowState.Minimized;
                ShowInTaskbar = false;
                Loaded += async (_, _) => await StartInstallAsync();
            }
        }

        private void RunQuietSystemChecks()
        {
            Task.Run(() =>
            {
                var rep = SystemChecks.Inspect();
                Dispatcher.Invoke(() =>
                {
                    _is64BitOk = rep.Is64BitOs;
                    _whpxSupported = rep.WhpxSupported;
                    ValidateTargetPath();
                });
            });
        }

        private async Task PeekOnlineManifestAsync()
        {
            if (_manifestUrl.Contains("YOUR_USERNAME", StringComparison.OrdinalIgnoreCase))
            {
                ModeBadgeTxt.Text = "Online Setup";
                return;
            }

            try
            {
                using var cts = new CancellationTokenSource(TimeSpan.FromSeconds(8));
                var manifest = await OnlinePackageDownloader.FetchManifestAsync(_manifestUrl, cts.Token);
                _cachedManifest = manifest;

                if (manifest.RequiredGb > 0.5)
                    _requiredGb = manifest.RequiredGb;

                string ver = string.IsNullOrWhiteSpace(manifest.Version) ? AppConstants.Version : manifest.Version;
                TitleVersionBadge.Text = $"v{ver}";
                HeroSubTxt.Text = $"{AppConstants.AndroidLabel} Emulator · Version {ver}";
                FooterVersionTxt.Text = $"{AppConstants.ProductName} · v{ver}";

                long dlSize = manifest.TotalDownloadBytes;
                ModeBadgeTxt.Text = dlSize > 0
                    ? $"Online · {OnlinePackageDownloader.FormatBytes(dlSize)}"
                    : "Online Setup";

                ValidateTargetPath();
            }
            catch
            {
                // Stay quiet during background peek; errors will be shown cleanly if Install is clicked.
            }
        }

        private void InstallPathBox_TextChanged(object sender, TextChangedEventArgs e)
        {
            ValidateTargetPath();
        }

        private bool ValidateTargetPath()
        {
            string path = InstallPathBox.Text.Trim();
            if (!_is64BitOk)
            {
                ShowNotice("64-bit Windows is required to run NEO RK.14.", isError: true);
                InstallBtn.IsEnabled = false;
                return false;
            }

            if (string.IsNullOrWhiteSpace(path))
            {
                SpaceHintTxt.Text = "";
                ShowNotice("Please select an installation folder.", isError: true);
                InstallBtn.IsEnabled = false;
                return false;
            }

            long freeBytes = SystemChecks.GetFreeSpaceBytes(path);
            double freeGb = freeBytes / (1024.0 * 1024.0 * 1024.0);
            bool enoughSpace = freeGb >= _requiredGb || freeBytes == 0;

            SpaceHintTxt.Text = freeBytes > 0
                ? $"{freeGb:F1} GB free · {_requiredGb:F1} GB needed"
                : $"{_requiredGb:F1} GB needed";
            SpaceHintTxt.Foreground = BrushFrom(enoughSpace ? "#94A3B8" : "#F87171");

            bool needsAdmin = IsProtectedSystemPath(path) && !SystemChecks.IsAdministrator();
            ElevateBtn.Visibility = needsAdmin ? Visibility.Visible : Visibility.Collapsed;

            if (needsAdmin)
            {
                ShowNotice("This folder needs Administrator permission. Click 'Restart as Admin' or choose another folder.", isError: false);
                InstallBtn.IsEnabled = false;
                return false;
            }

            if (!enoughSpace)
            {
                ShowNotice($"Not enough free space on drive {Path.GetPathRoot(path)}. At least {_requiredGb:F1} GB is required.", isError: true);
                InstallBtn.IsEnabled = false;
                return false;
            }

            if (!_whpxSupported)
            {
                ShowNotice("Windows Hypervisor is turned off. You can install now, and enable it in Windows Features later for best speed.", isError: false);
            }
            else
            {
                NoticeBanner.Visibility = Visibility.Collapsed;
            }

            InstallBtn.IsEnabled = true;
            return true;
        }

        private void ShowNotice(string text, bool isError)
        {
            NoticeTxt.Text = text;
            NoticeBanner.Background = BrushFrom(isError ? "#241118" : "#1E1912");
            NoticeBanner.BorderBrush = BrushFrom(isError ? "#7F1D1D" : "#78350F");
            NoticeTxt.Foreground = BrushFrom(isError ? "#FCA5A5" : "#FCD34D");
            NoticeBanner.Visibility = Visibility.Visible;
        }

        private static SolidColorBrush BrushFrom(string hex) =>
            new((Color)ColorConverter.ConvertFromString(hex));

        private static bool IsProtectedSystemPath(string targetPath)
        {
            try
            {
                string full = Path.GetFullPath(targetPath).TrimEnd('\\') + "\\";
                string pf = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles).TrimEnd('\\') + "\\";
                string pfx86 = Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86).TrimEnd('\\') + "\\";
                string win = Environment.GetFolderPath(Environment.SpecialFolder.Windows).TrimEnd('\\') + "\\";
                return full.StartsWith(pf, StringComparison.OrdinalIgnoreCase) ||
                       full.StartsWith(pfx86, StringComparison.OrdinalIgnoreCase) ||
                       full.StartsWith(win, StringComparison.OrdinalIgnoreCase);
            }
            catch { return false; }
        }

        private void TitleBar_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
        {
            if (e.LeftButton == MouseButtonState.Pressed) DragMove();
        }

        private void Minimize_Click(object sender, RoutedEventArgs e) => WindowState = WindowState.Minimized;

        private void Close_Click(object sender, RoutedEventArgs e)
        {
            if (!_isInstalling) Close();
        }

        private void Browse_Click(object sender, RoutedEventArgs e)
        {
            var dlg = new OpenFolderDialog
            {
                Title = "Select Install Folder",
                InitialDirectory = Directory.Exists(InstallPathBox.Text)
                    ? InstallPathBox.Text
                    : Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData)
            };
            if (dlg.ShowDialog(this) == true)
            {
                string chosen = dlg.FolderName.TrimEnd('\\');
                if (!chosen.EndsWith("NEO RK.14", StringComparison.OrdinalIgnoreCase) &&
                    !chosen.EndsWith("NeoKernel", StringComparison.OrdinalIgnoreCase))
                    chosen = Path.Combine(chosen, "NEO RK.14");
                InstallPathBox.Text = chosen;
            }
        }

        private void RestartAdmin_Click(object sender, RoutedEventArgs e)
        {
            try
            {
                string exe = !_isOnlineMode && File.Exists(_packagePath) ? _packagePath : Environment.ProcessPath!;
                string args = $"--dir \"{InstallPathBox.Text.Trim()}\"";
                if (_isOnlineMode && !_manifestUrl.Contains("YOUR_USERNAME", StringComparison.OrdinalIgnoreCase))
                    args += $" --manifest \"{_manifestUrl}\"";

                Process.Start(new ProcessStartInfo
                {
                    FileName = exe,
                    Arguments = args,
                    UseShellExecute = true,
                    Verb = "runas"
                });
                Application.Current.Shutdown();
            }
            catch { }
        }

        private void CancelInstall_Click(object sender, RoutedEventArgs e)
        {
            CancelInstallBtn.IsEnabled = false;
            CancelInstallBtn.Content = "Cancelling...";
            _installCts?.Cancel();
        }

        private async void Install_Click(object sender, RoutedEventArgs e)
        {
            if (!ValidateTargetPath()) return;
            await StartInstallAsync();
        }

        private void SetActiveStep(int stepIndex)
        {
            void StylePill(Border pill, TextBlock txt, int idx)
            {
                if (idx < stepIndex)
                {
                    pill.Background = BrushFrom("#0D2620");
                    pill.BorderBrush = BrushFrom("#10B981");
                    txt.Foreground = BrushFrom("#34D399");
                }
                else if (idx == stepIndex)
                {
                    pill.Background = BrushFrom("#211A3A");
                    pill.BorderBrush = BrushFrom("#7C3AED");
                    txt.Foreground = BrushFrom("#E9D5FF");
                }
                else
                {
                    pill.Background = BrushFrom("#131626");
                    pill.BorderBrush = BrushFrom("#242942");
                    txt.Foreground = BrushFrom("#64748B");
                }
            }

            Dispatcher.BeginInvoke(() =>
            {
                StylePill(Step1Pill, Step1Txt, 1);
                StylePill(Step2Pill, Step2Txt, 2);
                StylePill(Step3Pill, Step3Txt, 3);
            });
        }

        private async Task StartInstallAsync()
        {
            _isInstalling = true;
            _installCts?.Dispose();
            _installCts = new CancellationTokenSource();
            var ct = _installCts.Token;

            TitleCloseBtn.IsEnabled = false;
            CancelInstallBtn.IsEnabled = true;
            CancelInstallBtn.Content = "Cancel";
            CancelInstallBtn.Visibility = Visibility.Visible;
            WelcomePanel.Visibility = Visibility.Collapsed;
            ProgressPanel.Visibility = Visibility.Visible;
            InstallProgBar.Value = 0;

            string installDir = InstallPathBox.Text.Trim().TrimEnd('\\');
            _finalInstallDir = installDir;
            bool landscape = OptLandscape.IsChecked == true;
            bool makeDesktop = OptDesktop.IsChecked == true;
            bool makeStart = OptStartMenu.IsChecked == true;

            try
            {
                if (_isOnlineMode)
                    await ExecuteOnlineInstallationAsync(installDir, landscape, makeDesktop, makeStart, ct);
                else
                    await Task.Run(() => ExecuteOfflineInstallation(installDir, landscape, makeDesktop, makeStart, ct), ct);

                _isInstalling = false;
                TitleCloseBtn.IsEnabled = true;

                if (_silent)
                {
                    Application.Current.Shutdown(0);
                    return;
                }

                ProgressPanel.Visibility = Visibility.Collapsed;
                CompletePanel.Visibility = Visibility.Visible;
                DoneLocationTxt.Text = $"Installed to {installDir}";
                FooterStatusTxt.Text = "Installation complete";
            }
            catch (OperationCanceledException)
            {
                _isInstalling = false;
                TitleCloseBtn.IsEnabled = true;
                if (_silent)
                {
                    Application.Current.Shutdown(2);
                    return;
                }
                ProgressPanel.Visibility = Visibility.Collapsed;
                WelcomePanel.Visibility = Visibility.Visible;
                FooterStatusTxt.Text = "Installation cancelled";
            }
            catch (Exception ex)
            {
                _isInstalling = false;
                TitleCloseBtn.IsEnabled = true;
                try
                {
                    File.WriteAllText(
                        Path.Combine(Path.GetTempPath(), "NEO_RK14_Setup_Error.log"),
                        $"{DateTime.Now:O}\r\n{ex}\r\n");
                }
                catch { }
                if (_silent)
                {
                    Application.Current.Shutdown(1);
                    return;
                }
                MessageBox.Show(this, ex.Message, "NEO RK.14 Setup", MessageBoxButton.OK, MessageBoxImage.Error);
                ProgressPanel.Visibility = Visibility.Collapsed;
                WelcomePanel.Visibility = Visibility.Visible;
            }
        }

        private async Task ExecuteOnlineInstallationAsync(
            string installDir,
            bool landscape,
            bool makeDesktop,
            bool makeStart,
            CancellationToken ct)
        {
            SetActiveStep(1);
            UpdateUi("Downloading NEO RK.14...", "Connecting to GitHub...", 0, "Checking release...", "0%", force: true);

            var manifest = _cachedManifest ?? await OnlinePackageDownloader.FetchManifestAsync(_manifestUrl, ct);
            _cachedManifest = manifest;

            string ver = string.IsNullOrWhiteSpace(manifest.Version) ? AppConstants.Version : manifest.Version;
            string cacheDir = OnlinePackageDownloader.GetCacheDir(ver);

            var downloaded = await OnlinePackageDownloader.DownloadAllAsync(
                manifest,
                cacheDir,
                prog =>
                {
                    double pct = prog.TotalBytes > 0
                        ? Math.Clamp((double)prog.DoneBytes * 100.0 / prog.TotalBytes, 0, 100)
                        : 0;

                    string doneStr = OnlinePackageDownloader.FormatBytes(prog.DoneBytes);
                    string totalStr = OnlinePackageDownloader.FormatBytes(prog.TotalBytes);
                    string speedStr = prog.SpeedBytesPerSec >= 1024
                        ? $" · {prog.SpeedBytesPerSec / (1024.0 * 1024.0):F1} MB/s"
                        : "";
                    string etaStr = OnlinePackageDownloader.FormatEta(prog.EtaSeconds);
                    string right = string.IsNullOrEmpty(etaStr) ? $"{pct:F0}%" : $"{pct:F0}% · {etaStr}";

                    UpdateUi(
                        "Downloading NEO RK.14...",
                        prog.StatusText,
                        pct,
                        $"{doneStr} / {totalStr}{speedStr}",
                        right,
                        force: prog.DoneBytes >= prog.TotalBytes);
                },
                ct);

            await Task.Run(() =>
            {
                ct.ThrowIfCancellationRequested();
                SetActiveStep(2);
                UpdateUi("Installing NEO RK.14...", "Preparing folder...", 0, "Preparing...", "0%", force: true);

                EmulatorControl.StopAllCleanly(installDir);
                Directory.CreateDirectory(installDir);

                // Count total uncompressed bytes across all downloaded zip archives
                long totalBytes = 0;
                foreach (var item in downloaded)
                {
                    using var z = ZipFile.OpenRead(item.LocalPath);
                    foreach (var entry in z.Entries) totalBytes += entry.Length;
                }
                if (totalBytes <= 0) totalBytes = 1;

                long doneBytes = 0;
                var sw = Stopwatch.StartNew();

                foreach (var item in downloaded)
                {
                    ct.ThrowIfCancellationRequested();
                    string destRoot = item.Asset.Target.Equals("sysimg", StringComparison.OrdinalIgnoreCase)
                        ? Path.Combine(installDir, "sdk", "system-images", "android-34", "os1_custom")
                        : installDir;

                    using var zip = ZipFile.OpenRead(item.LocalPath);
                    ExtractZipWithProgress(zip, destRoot, ref doneBytes, totalBytes, sw, ct);
                }

                // Best-effort refresh of default_wallpaper.jpg directly from GitHub main branch
                try
                {
                    string wpDest = Path.Combine(installDir, "assets", "default_wallpaper.jpg");
                    OnlinePackageDownloader.TryFetchLatestWallpaperAsync(_manifestUrl, manifest, wpDest, ct)
                        .GetAwaiter().GetResult();
                }
                catch { }

                FinalizeInstallation(installDir, totalBytes, landscape, makeDesktop, makeStart);

                // Clean up temporary downloaded zip cache after successful install
                try { Directory.Delete(cacheDir, recursive: true); } catch { }
            }, ct);
        }

        private void ExecuteOfflineInstallation(
            string installDir,
            bool landscape,
            bool makeDesktop,
            bool makeStart,
            CancellationToken ct)
        {
            if (!PackageLayout.TryRead(_packagePath, out var layout))
                throw new InvalidDataException("Installer package data is missing or damaged.");

            SetActiveStep(2);
            UpdateUi("Installing NEO RK.14...", "Preparing folder...", 0, "Preparing...", "0%", force: true);
            EmulatorControl.StopAllCleanly(installDir);
            Directory.CreateDirectory(installDir);

            using var pkgFs = new FileStream(_packagePath, FileMode.Open, FileAccess.Read, FileShare.Read);
            using var payStream = new BoundedReadStream(pkgFs, layout.PayloadOffset, layout.PayloadLength);
            using var payZip = new ZipArchive(payStream, ZipArchiveMode.Read, leaveOpen: true);

            using var sysStream = new BoundedReadStream(pkgFs, layout.SysImgOffset, layout.SysImgLength);
            using var sysZip = new ZipArchive(sysStream, ZipArchiveMode.Read, leaveOpen: true);

            long totalBytes = 0;
            foreach (var e in payZip.Entries) totalBytes += e.Length;
            foreach (var e in sysZip.Entries) totalBytes += e.Length;
            if (totalBytes <= 0) totalBytes = 1;

            long doneBytes = 0;
            var sw = Stopwatch.StartNew();

            ExtractZipWithProgress(payZip, installDir, ref doneBytes, totalBytes, sw, ct);
            string sysImgDest = Path.Combine(installDir, "sdk", "system-images", "android-34", "os1_custom");
            ExtractZipWithProgress(sysZip, sysImgDest, ref doneBytes, totalBytes, sw, ct);

            FinalizeInstallation(installDir, totalBytes, landscape, makeDesktop, makeStart);
        }

        private void ExtractZipWithProgress(
            ZipArchive zip,
            string destRoot,
            ref long doneBytes,
            long totalBytes,
            Stopwatch sw,
            CancellationToken ct)
        {
            byte[] buf = new byte[1024 * 1024];
            string normRoot = Path.GetFullPath(destRoot).TrimEnd('\\') + "\\";

            foreach (var entry in zip.Entries)
            {
                ct.ThrowIfCancellationRequested();
                string rel = entry.FullName.Replace('/', Path.DirectorySeparatorChar).TrimStart(Path.DirectorySeparatorChar);
                if (string.IsNullOrEmpty(rel)) continue;

                string fullDest = Path.GetFullPath(Path.Combine(destRoot, rel));
                if (!fullDest.StartsWith(normRoot, StringComparison.OrdinalIgnoreCase)) continue;

                if (entry.FullName.EndsWith("/") || entry.FullName.EndsWith("\\"))
                {
                    Directory.CreateDirectory(fullDest);
                    continue;
                }

                Directory.CreateDirectory(Path.GetDirectoryName(fullDest)!);
                using var src = entry.Open();
                using var dst = new FileStream(fullDest, FileMode.Create, FileAccess.Write, FileShare.None, buf.Length);
                int r;
                while ((r = src.Read(buf, 0, buf.Length)) > 0)
                {
                    ct.ThrowIfCancellationRequested();
                    dst.Write(buf, 0, r);
                    doneBytes += r;

                    double pct = Math.Clamp((double)doneBytes * 100.0 / totalBytes, 0, 100);
                    double? eta = sw.Elapsed.TotalSeconds > 0.5 && doneBytes > 0 && totalBytes > doneBytes
                        ? (totalBytes - doneBytes) / (doneBytes / sw.Elapsed.TotalSeconds)
                        : null;
                    string etaStr = OnlinePackageDownloader.FormatEta(eta);
                    string right = string.IsNullOrEmpty(etaStr) ? $"{pct:F0}%" : $"{pct:F0}% · {etaStr}";

                    UpdateUi(
                        "Installing NEO RK.14...",
                        "Copying emulator files...",
                        pct,
                        $"{OnlinePackageDownloader.FormatBytes(doneBytes)} / {OnlinePackageDownloader.FormatBytes(totalBytes)}",
                        right,
                        force: false);
                }
            }
        }

        private void FinalizeInstallation(
            string installDir,
            long totalBytes,
            bool landscape,
            bool makeDesktop,
            bool makeStart)
        {
            Dispatcher.BeginInvoke(() => CancelInstallBtn.Visibility = Visibility.Collapsed);
            SetActiveStep(3);
            UpdateUi("Finishing setup...", "Creating shortcuts...", 100, "Almost done...", "100%", force: true);

            Directory.CreateDirectory(Path.Combine(installDir, "sdk", "platforms"));
            AvdManager.WriteAvdMetadataAndPreset(installDir, landscape);

            if (SystemChecks.IsAdministrator())
            {
                GrantUsersModifyAcl(Path.Combine(installDir, "avd"));
                GrantUsersModifyAcl(Path.Combine(installDir, "emulator", "profiles"));
            }

            string launcherExe = Path.Combine(installDir, "NeoKernel.exe");
            string iconPath = Path.Combine(installDir, "assets", "logo.ico");

            if (makeDesktop)
                ShortcutAndRegistry.CreateShortcut(ShortcutAndRegistry.DesktopShortcutPath(), launcherExe, "", installDir, iconPath, "Launch NEO RK.14");

            if (makeStart)
            {
                string sm = ShortcutAndRegistry.StartMenuFolder();
                ShortcutAndRegistry.CreateShortcut(Path.Combine(sm, $"{AppConstants.ProductName}.lnk"), launcherExe, "", installDir, iconPath, "Launch NEO RK.14");
                ShortcutAndRegistry.CreateShortcut(Path.Combine(sm, $"Uninstall {AppConstants.ProductName}.lnk"), launcherExe, "--uninstall", installDir, iconPath, "Uninstall NEO RK.14");
            }

            ShortcutAndRegistry.RegisterUninstall(
                installDir,
                totalBytes / 1024,
                machineWide: SystemChecks.IsAdministrator() && IsProtectedSystemPath(installDir));
        }

        private static void GrantUsersModifyAcl(string folder)
        {
            try
            {
                if (!Directory.Exists(folder)) return;
                var p = Process.Start(new ProcessStartInfo
                {
                    FileName = "icacls.exe",
                    Arguments = $"\"{folder}\" /grant *S-1-5-32-545:(OI)(CI)M /T /Q",
                    UseShellExecute = false,
                    CreateNoWindow = true
                });
                p?.WaitForExit(10000);
            }
            catch { }
        }

        private void UpdateUi(string title, string sub, double pct, string leftText, string rightText, bool force)
        {
            var now = DateTime.UtcNow;
            if (!force && (now - _lastUiTick).TotalMilliseconds < 70) return;
            _lastUiTick = now;

            Dispatcher.BeginInvoke(() =>
            {
                PhaseTitleTxt.Text = title;
                PhaseSubTxt.Text = sub;
                InstallProgBar.Value = pct;
                ProgressLeftTxt.Text = leftText;
                ProgressRightTxt.Text = rightText;
            });
        }

        private void Finish_Click(object sender, RoutedEventArgs e)
        {
            if (LaunchNowCheck.IsChecked == true && !_noLaunch)
            {
                string launcherExe = Path.Combine(_finalInstallDir, "NeoKernel.exe");
                if (File.Exists(launcherExe))
                    Process.Start(new ProcessStartInfo { FileName = launcherExe, WorkingDirectory = _finalInstallDir, UseShellExecute = true });
            }
            Application.Current.Shutdown(0);
        }
    }
}
