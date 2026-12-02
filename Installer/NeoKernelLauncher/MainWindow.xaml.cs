using System;
using System.Diagnostics;
using System.IO;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Threading;
using NeoKernel.Shared;

namespace NeoKernel.Launcher
{
    public partial class MainWindow : Window
    {
        private readonly string _installDir;
        private readonly DispatcherTimer _pollTimer;

        public MainWindow(string installDir)
        {
            InitializeComponent();
            _installDir = installDir;
            VersionBadgeTxt.Text = $"v{AppConstants.Version}";
            FooterVersionTxt.Text = $"{AppConstants.ProductName} · v{AppConstants.Version}";

            LoadProfileIntoUi();
            RunQuietHardwareCheck();

            _pollTimer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(1200) };
            _pollTimer.Tick += (_, _) => RefreshRuntimeStatus();
            _pollTimer.Start();
            RefreshRuntimeStatus();
        }

        private void RunQuietHardwareCheck()
        {
            Task.Run(() =>
            {
                var report = SystemChecks.Inspect();
                Dispatcher.Invoke(() =>
                {
                    HvWarningBar.Visibility = report.WhpxSupported ? Visibility.Collapsed : Visibility.Visible;
                });
            });
        }

        private void LoadProfileIntoUi()
        {
            var (isLand, cores, ram) = AvdManager.ReadCurrentProfile(_installDir);
            DisplayModeBox.SelectedIndex = isLand ? 0 : 1;
            SelectByTag(CpuBox, cores.ToString(), 1);
            SelectByTag(RamBox, ram.ToString(), 1);
        }

        private static void SelectByTag(ComboBox box, string tag, int fallbackIdx)
        {
            for (int i = 0; i < box.Items.Count; i++)
            {
                if (box.Items[i] is ComboBoxItem item && string.Equals(item.Tag?.ToString(), tag, StringComparison.Ordinal))
                {
                    box.SelectedIndex = i;
                    return;
                }
            }
            box.SelectedIndex = fallbackIdx;
        }

        private void RefreshRuntimeStatus()
        {
            bool running = EmulatorControl.IsEmulatorRunning();
            bool km = EmulatorControl.IsKeymapperRunning();

            LaunchBtn.IsEnabled = !running;
            StopBtn.IsEnabled = running;
            LaunchIcon.Visibility = running ? Visibility.Collapsed : Visibility.Visible;
            LaunchBtnText.Text = running ? "Running" : "Play";

            StatusDot.Fill = BrushFrom(running ? "#10B981" : "#64748B");
            StatusText.Text = running ? "Running" : "Ready";
            HeroStateTxt.Text = running
                ? $"{AppConstants.AndroidLabel} · Running"
                : $"{AppConstants.AndroidLabel} · Ready to play";

            KmToggleBtn.Content = km ? "Keymapper: On" : "Keymapper: Off";
            KmToggleBtn.Foreground = BrushFrom(km ? "#34D399" : "#94A3B8");
        }

        private static SolidColorBrush BrushFrom(string hex) =>
            new((Color)ColorConverter.ConvertFromString(hex));

        private void TitleBar_MouseLeftButtonDown(object sender, MouseButtonEventArgs e)
        {
            if (e.LeftButton == MouseButtonState.Pressed) DragMove();
        }

        private void Minimize_Click(object sender, RoutedEventArgs e) => WindowState = WindowState.Minimized;
        private void Close_Click(object sender, RoutedEventArgs e) => Close();

        private void Launch_Click(object sender, RoutedEventArgs e)
        {
            try
            {
                EmulatorControl.LaunchEmulator(_installDir, AutoKmCheck.IsChecked == true);
                SettingsMsg.Foreground = BrushFrom("#38BDF8");
                SettingsMsg.Text = "Starting...";
                RefreshRuntimeStatus();
            }
            catch (Exception ex)
            {
                MessageBox.Show(this, ex.Message, "NEO RK.14", MessageBoxButton.OK, MessageBoxImage.Error);
            }
        }

        private async void Stop_Click(object sender, RoutedEventArgs e)
        {
            StopBtn.IsEnabled = false;
            StatusText.Text = "Stopping...";
            HeroStateTxt.Text = "Shutting down...";
            await Task.Run(() => EmulatorControl.StopAllCleanly(_installDir));
            SettingsMsg.Text = "";
            RefreshRuntimeStatus();
        }

        private void ApplySettings_Click(object sender, RoutedEventArgs e)
        {
            if (EmulatorControl.IsEmulatorRunning())
            {
                SettingsMsg.Foreground = BrushFrom("#F59E0B");
                SettingsMsg.Text = "Stop emulator first";
                return;
            }

            bool land = DisplayModeBox.SelectedIndex == 0;
            int cores = int.TryParse((CpuBox.SelectedItem as ComboBoxItem)?.Tag?.ToString(), out int c) ? c : 6;
            int ram = int.TryParse((RamBox.SelectedItem as ComboBoxItem)?.Tag?.ToString(), out int r) ? r : 6144;

            AvdManager.UpdateHardwareTuning(_installDir, cores, ram, land);
            SettingsMsg.Foreground = BrushFrom("#34D399");
            SettingsMsg.Text = "Saved";
        }

        private void Keymapper_Click(object sender, RoutedEventArgs e)
        {
            if (EmulatorControl.IsKeymapperRunning())
            {
                foreach (var p in Process.GetProcessesByName("os1_keymapper"))
                {
                    try { p.Kill(); } catch { }
                }
            }
            else
            {
                EmulatorControl.LaunchKeymapper(_installDir);
            }
            RefreshRuntimeStatus();
        }

        private void AdbTerminal_Click(object sender, RoutedEventArgs e)
        {
            string pt = Path.Combine(_installDir, "sdk", "platform-tools");
            if (!Directory.Exists(pt)) pt = _installDir;
            Process.Start(new ProcessStartInfo
            {
                FileName = "cmd.exe",
                Arguments = $"/k \"title NEO RK.14 ADB Terminal & set PATH={pt};%PATH% & echo NEO RK.14 ADB ready. Run: adb devices\"",
                WorkingDirectory = pt,
                UseShellExecute = true
            });
        }

        private void OpenFolder_Click(object sender, RoutedEventArgs e)
        {
            Process.Start(new ProcessStartInfo { FileName = _installDir, UseShellExecute = true });
        }

        private void OpenUninstall_Click(object sender, RoutedEventArgs e)
        {
            var uw = new UninstallWindow(_installDir, false);
            uw.Show();
            Close();
        }
    }
}
