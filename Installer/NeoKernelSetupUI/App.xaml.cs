using System;
using System.Windows;
using NeoKernel.Shared;

namespace NeoKernel.Setup
{
    public partial class App : Application
    {
        protected override void OnStartup(StartupEventArgs e)
        {
            base.OnStartup(e);

            string? pkgPath = null;
            string? customDir = null;
            string? manifestUrl = null;
            string? repo = null;
            string? tag = null;
            bool forceOnline = false;
            bool silent = false;
            bool noLaunch = false;
            bool portrait = false;

            for (int i = 0; i < e.Args.Length; i++)
            {
                string arg = e.Args[i];
                if (arg.Equals("--package", StringComparison.OrdinalIgnoreCase) && i + 1 < e.Args.Length)
                    pkgPath = e.Args[++i];
                else if (arg.Equals("--dir", StringComparison.OrdinalIgnoreCase) && i + 1 < e.Args.Length)
                    customDir = e.Args[++i];
                else if (arg.Equals("--manifest", StringComparison.OrdinalIgnoreCase) && i + 1 < e.Args.Length)
                    manifestUrl = e.Args[++i];
                else if (arg.Equals("--repo", StringComparison.OrdinalIgnoreCase) && i + 1 < e.Args.Length)
                    repo = e.Args[++i];
                else if (arg.Equals("--tag", StringComparison.OrdinalIgnoreCase) && i + 1 < e.Args.Length)
                    tag = e.Args[++i];
                else if (arg.Equals("--online", StringComparison.OrdinalIgnoreCase))
                    forceOnline = true;
                else if (arg.Equals("--silent", StringComparison.OrdinalIgnoreCase))
                    silent = true;
                else if (arg.Equals("--no-launch", StringComparison.OrdinalIgnoreCase))
                    noLaunch = true;
                else if (arg.Equals("--portrait", StringComparison.OrdinalIgnoreCase))
                    portrait = true;
            }

            if (string.IsNullOrWhiteSpace(pkgPath))
                pkgPath = Environment.ProcessPath!;

            bool hasOfflinePayload = !forceOnline && string.IsNullOrWhiteSpace(manifestUrl) && string.IsNullOrWhiteSpace(repo)
                                     && PackageLayout.TryRead(pkgPath, out _);

            string resolvedManifest = !string.IsNullOrWhiteSpace(manifestUrl)
                ? manifestUrl.Trim()
                : AppConstants.BuildManifestUrl(
                    string.IsNullOrWhiteSpace(repo) ? AppConstants.DefaultGitHubRepo : repo.Trim(),
                    string.IsNullOrWhiteSpace(tag) ? AppConstants.DefaultReleaseTag : tag.Trim());

            var win = new InstallerWindow(
                packagePath: pkgPath,
                isOnlineMode: !hasOfflinePayload,
                manifestUrl: resolvedManifest,
                initialDir: customDir ?? AppConstants.DefaultInstallDir(),
                silent: silent,
                noLaunch: noLaunch,
                forcePortrait: portrait);

            MainWindow = win;
            win.Show();
        }
    }
}
