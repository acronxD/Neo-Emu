using System;
using System.Diagnostics;
using System.IO;
using System.Threading.Tasks;
using System.Windows;
using NeoKernel.Shared;

namespace NeoKernel.Launcher
{
    public partial class UninstallWindow : Window
    {
        private readonly string _installDir;
        private readonly bool _silent;

        public UninstallWindow(string installDir, bool silent)
        {
            InitializeComponent();
            _installDir = installDir.TrimEnd('\\');
            _silent = silent;
            PathLabel.Text = _installDir;

            if (_silent)
                Loaded += async (_, _) => await RunUninstallAsync(keepData: false);
        }

        private void Cancel_Click(object sender, RoutedEventArgs e) => Close();

        private async void Uninstall_Click(object sender, RoutedEventArgs e)
        {
            await RunUninstallAsync(KeepDataCheck.IsChecked == true);
        }

        private async Task RunUninstallAsync(bool keepData)
        {
            UninstallBtn.IsEnabled = false;
            CancelBtn.IsEnabled = false;
            KeepDataCheck.IsEnabled = false;
            ProgBar.Visibility = Visibility.Visible;

            StatusTxt.Text = "Stopping emulator...";
            ProgBar.Value = 20;
            await Task.Run(() => EmulatorControl.StopAllCleanly(_installDir));

            StatusTxt.Text = "Removing shortcuts...";
            ProgBar.Value = 45;
            await Task.Run(() =>
            {
                ShortcutAndRegistry.RemoveShortcuts();
                ShortcutAndRegistry.UnregisterUninstall();
            });

            StatusTxt.Text = "Removing files...";
            ProgBar.Value = 75;
            await Task.Run(() =>
            {
                string[] dirs = keepData
                    ? new[] { "emulator", "sdk", "assets" }
                    : new[] { "emulator", "sdk", "assets", "avd" };
                foreach (string d in dirs)
                {
                    string p = Path.Combine(_installDir, d);
                    try { if (Directory.Exists(p)) Directory.Delete(p, true); } catch { }
                }
            });

            ProgBar.Value = 100;
            StatusTxt.Text = "Done.";

            string selfExe = Environment.ProcessPath!;
            string cleanupCmd = keepData
                ? $"ping -n 3 127.0.0.1 >nul & del /f /q \"{selfExe}\""
                : $"ping -n 3 127.0.0.1 >nul & del /f /q \"{selfExe}\" & rmdir /s /q \"{_installDir}\"";

            Process.Start(new ProcessStartInfo
            {
                FileName = "cmd.exe",
                Arguments = $"/c {cleanupCmd}",
                WorkingDirectory = Path.GetTempPath(),
                WindowStyle = ProcessWindowStyle.Hidden,
                CreateNoWindow = true,
                UseShellExecute = false
            });

            if (!_silent)
                await Task.Delay(600);
            Application.Current.Shutdown();
        }
    }
}
