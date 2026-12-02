using System;
using System.IO;
using System.Linq;
using System.Windows;

namespace NeoKernel.Launcher
{
    public partial class App : Application
    {
        protected override void OnStartup(StartupEventArgs e)
        {
            base.OnStartup(e);

            bool uninstall = e.Args.Any(a => a.Equals("--uninstall", StringComparison.OrdinalIgnoreCase));
            bool silent = e.Args.Any(a => a.Equals("--silent", StringComparison.OrdinalIgnoreCase));
            bool provisionKsu = e.Args.Any(a => a.Equals("--provision-ksu", StringComparison.OrdinalIgnoreCase));
            string installDir = Path.GetDirectoryName(Environment.ProcessPath!) ?? AppContext.BaseDirectory;

            if (provisionKsu)
            {
                NeoKernel.Shared.EmulatorControl.EnsureKernelSuProvisioned(installDir);
                Environment.Exit(0);
                return;
            }

            if (uninstall)
            {
                var win = new UninstallWindow(installDir, silent);
                MainWindow = win;
                win.Show();
            }
            else
            {
                var win = new MainWindow(installDir);
                MainWindow = win;
                win.Show();
            }
        }
    }
}
