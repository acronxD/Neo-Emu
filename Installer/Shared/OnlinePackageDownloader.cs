using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Net.Http.Headers;
using System.Security.Cryptography;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Threading;
using System.Threading.Tasks;

namespace NeoKernel.Shared
{
    public sealed class ReleaseManifest
    {
        [JsonPropertyName("product")]
        public string Product { get; set; } = AppConstants.ProductName;

        [JsonPropertyName("version")]
        public string Version { get; set; } = AppConstants.Version;

        [JsonPropertyName("required_gb")]
        public double RequiredGb { get; set; } = 4.5;

        [JsonPropertyName("assets")]
        public List<ReleaseAsset> Assets { get; set; } = new();

        [JsonIgnore]
        public long TotalDownloadBytes => Assets.Sum(a => Math.Max(0, a.Size));
    }

    public sealed class ReleaseAsset
    {
        [JsonPropertyName("name")]
        public string Name { get; set; } = "";

        [JsonPropertyName("url")]
        public string Url { get; set; } = "";

        [JsonPropertyName("size")]
        public long Size { get; set; }

        [JsonPropertyName("sha256")]
        public string Sha256 { get; set; } = "";

        /// <summary>"root" (install folder) or "sysimg" (sdk\system-images\android-34\os1_custom).</summary>
        [JsonPropertyName("target")]
        public string Target { get; set; } = "root";
    }

    public readonly record struct DownloadProgress(
        long DoneBytes,
        long TotalBytes,
        double SpeedBytesPerSec,
        double? EtaSeconds,
        string StatusText,
        string CurrentAssetName,
        int AssetIndex,
        int AssetCount);

    public sealed record DownloadedAsset(ReleaseAsset Asset, string LocalPath);

    public static class OnlinePackageDownloader
    {
        private static readonly JsonSerializerOptions JsonOpts = new()
        {
            PropertyNameCaseInsensitive = true,
            ReadCommentHandling = JsonCommentHandling.Skip,
            AllowTrailingCommas = true
        };

        private static HttpClient CreateClient()
        {
            var handler = new SocketsHttpHandler
            {
                AllowAutoRedirect = true,
                MaxAutomaticRedirections = 10,
                AutomaticDecompression = DecompressionMethods.GZip | DecompressionMethods.Deflate,
                ConnectTimeout = TimeSpan.FromSeconds(20),
                PooledConnectionLifetime = TimeSpan.FromMinutes(10)
            };
            var client = new HttpClient(handler)
            {
                Timeout = Timeout.InfiniteTimeSpan
            };
            client.DefaultRequestHeaders.UserAgent.ParseAdd($"NEO-RK14-Setup/{AppConstants.Version}");
            client.DefaultRequestHeaders.Accept.Add(new MediaTypeWithQualityHeaderValue("*/*"));
            return client;
        }

        public static string GetCacheDir(string version)
        {
            string safeVer = string.Concat((version ?? AppConstants.Version)
                .Select(ch => char.IsLetterOrDigit(ch) || ch == '.' || ch == '-' ? ch : '_'));
            return Path.Combine(Path.GetTempPath(), "NEO_RK14_SetupCache", safeVer);
        }

        public static async Task<ReleaseManifest> FetchManifestAsync(string manifestUrl, CancellationToken ct)
        {
            if (string.IsNullOrWhiteSpace(manifestUrl) || manifestUrl.Contains("YOUR_USERNAME", StringComparison.OrdinalIgnoreCase))
            {
                throw new InvalidOperationException(
                    "Online download link is not configured yet. Update the GitHub repository in build_installer.ps1 or run with --repo owner/repo.");
            }

            if (!Uri.TryCreate(manifestUrl, UriKind.Absolute, out var manifestUri))
                throw new InvalidOperationException($"Invalid download URL: {manifestUrl}");

            using var client = CreateClient();
            using var reqCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            reqCts.CancelAfter(TimeSpan.FromSeconds(30));

            HttpResponseMessage resp;
            try
            {
                resp = await client.GetAsync(manifestUri, HttpCompletionOption.ResponseContentRead, reqCts.Token);
            }
            catch (OperationCanceledException) when (!ct.IsCancellationRequested)
            {
                throw new IOException("Could not reach GitHub. Please check your internet connection and try again.");
            }
            catch (HttpRequestException)
            {
                throw new IOException("Unable to connect to the download server. Check your internet connection and try again.");
            }

            using (resp)
            {
                if (resp.StatusCode == HttpStatusCode.NotFound)
                    throw new IOException("Release package was not found on GitHub. Make sure the release is published with manifest.json.");
                if (!resp.IsSuccessStatusCode)
                    throw new IOException($"Download server returned an error ({(int)resp.StatusCode}). Please try again later.");

                string json = await resp.Content.ReadAsStringAsync(reqCts.Token);
                var manifest = JsonSerializer.Deserialize<ReleaseManifest>(json, JsonOpts)
                    ?? throw new InvalidDataException("Release manifest is empty or invalid.");

                if (manifest.Assets == null || manifest.Assets.Count == 0)
                    throw new InvalidDataException("Release manifest does not list any downloadable files.");

                // Resolve relative URLs against the original manifest request directory
                // (not the final CDN redirect host like objects.githubusercontent.com).
                var baseDirUri = new Uri(manifestUri, "./");
                foreach (var asset in manifest.Assets)
                {
                    if (string.IsNullOrWhiteSpace(asset.Name))
                        throw new InvalidDataException("Release manifest contains an asset without a filename.");

                    string rawUrl = string.IsNullOrWhiteSpace(asset.Url) ? asset.Name : asset.Url.Trim();
                    if (!Uri.TryCreate(rawUrl, UriKind.Absolute, out _))
                        asset.Url = new Uri(baseDirUri, rawUrl).AbsoluteUri;
                }

                return manifest;
            }
        }

        public static async Task<List<DownloadedAsset>> DownloadAllAsync(
            ReleaseManifest manifest,
            string cacheDir,
            Action<DownloadProgress> onProgress,
            CancellationToken ct)
        {
            Directory.CreateDirectory(cacheDir);
            using var client = CreateClient();

            long totalExpected = manifest.Assets.Sum(a => Math.Max(0L, a.Size));
            long completedBeforeCurrent = 0;
            var results = new List<DownloadedAsset>(manifest.Assets.Count);

            for (int idx = 0; idx < manifest.Assets.Count; idx++)
            {
                ct.ThrowIfCancellationRequested();
                var asset = manifest.Assets[idx];
                string safeName = Path.GetFileName(asset.Name);
                string finalPath = Path.Combine(cacheDir, safeName);
                string partPath = finalPath + ".part";

                // Reuse already verified cached file if present
                if (File.Exists(finalPath))
                {
                    long existingSize = new FileInfo(finalPath).Length;
                    bool sizeOk = asset.Size <= 0 || existingSize == asset.Size;
                    if (sizeOk)
                    {
                        if (string.IsNullOrWhiteSpace(asset.Sha256))
                        {
                            completedBeforeCurrent += existingSize;
                            results.Add(new DownloadedAsset(asset, finalPath));
                            continue;
                        }

                        onProgress(new DownloadProgress(
                            completedBeforeCurrent + existingSize,
                            Math.Max(totalExpected, completedBeforeCurrent + existingSize),
                            0, null, "Verifying cached files...", safeName, idx + 1, manifest.Assets.Count));

                        string cachedHash = await ComputeSha256Async(finalPath, ct);
                        if (cachedHash.Equals(asset.Sha256.Trim(), StringComparison.OrdinalIgnoreCase))
                        {
                            completedBeforeCurrent += existingSize;
                            results.Add(new DownloadedAsset(asset, finalPath));
                            continue;
                        }
                    }

                    try { File.Delete(finalPath); } catch { }
                }

                await DownloadSingleWithResumeAsync(
                    client,
                    asset,
                    partPath,
                    finalPath,
                    completedBeforeCurrent,
                    totalExpected,
                    idx + 1,
                    manifest.Assets.Count,
                    onProgress,
                    ct);

                long finalLen = new FileInfo(finalPath).Length;
                completedBeforeCurrent += finalLen;
                results.Add(new DownloadedAsset(asset, finalPath));
            }

            return results;
        }

        private static async Task DownloadSingleWithResumeAsync(
            HttpClient client,
            ReleaseAsset asset,
            string partPath,
            string finalPath,
            long baseCompleted,
            long overallTotal,
            int assetIdx,
            int assetCount,
            Action<DownloadProgress> onProgress,
            CancellationToken ct)
        {
            const int maxAttempts = 4;
            string safeName = Path.GetFileName(asset.Name);
            Exception? lastError = null;

            for (int attempt = 1; attempt <= maxAttempts; attempt++)
            {
                ct.ThrowIfCancellationRequested();
                try
                {
                    long existingPartLen = File.Exists(partPath) ? new FileInfo(partPath).Length : 0;
                    if (asset.Size > 0 && existingPartLen > asset.Size)
                    {
                        try { File.Delete(partPath); } catch { }
                        existingPartLen = 0;
                    }

                    // If partial file already reached target size, jump straight to verify
                    if (asset.Size > 0 && existingPartLen == asset.Size)
                    {
                        await VerifyAndFinalizeAsync(asset, partPath, finalPath, baseCompleted + existingPartLen, Math.Max(overallTotal, baseCompleted + existingPartLen), assetIdx, assetCount, onProgress, ct);
                        return;
                    }

                    using var req = new HttpRequestMessage(HttpMethod.Get, asset.Url);
                    if (existingPartLen > 0)
                        req.Headers.Range = new RangeHeaderValue(existingPartLen, null);

                    using var headerCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
                    headerCts.CancelAfter(TimeSpan.FromSeconds(30));

                    using var resp = await client.SendAsync(req, HttpCompletionOption.ResponseHeadersRead, headerCts.Token);

                    if (resp.StatusCode == HttpStatusCode.RequestedRangeNotSatisfiable)
                    {
                        try { File.Delete(partPath); } catch { }
                        existingPartLen = 0;
                        continue;
                    }

                    if (!resp.IsSuccessStatusCode)
                        throw new IOException($"Download failed ({(int)resp.StatusCode}).");

                    bool isResumed = resp.StatusCode == HttpStatusCode.PartialContent && existingPartLen > 0;
                    long fileOffset = isResumed ? existingPartLen : 0;
                    long contentLen = resp.Content.Headers.ContentLength ?? 0;
                    long assetExpectedLen = asset.Size > 0 ? asset.Size : (isResumed ? fileOffset + contentLen : contentLen);
                    long effectiveTotal = Math.Max(overallTotal, baseCompleted + assetExpectedLen);
                    if (effectiveTotal <= 0) effectiveTotal = 1;

                    await using var netStream = await resp.Content.ReadAsStreamAsync(ct);
                    await using (var fs = new FileStream(
                        partPath,
                        isResumed ? FileMode.Append : FileMode.Create,
                        FileAccess.Write,
                        FileShare.None,
                        256 * 1024,
                        useAsync: true))
                    {
                        byte[] buf = new byte[128 * 1024];
                        long fileDone = fileOffset;
                        long sessionBytes = 0;
                        var sessionSw = Stopwatch.StartNew();
                        var tickSw = Stopwatch.StartNew();
                        long tickBytes = 0;
                        double smoothSpeed = 0;

                        while (true)
                        {
                            using var readCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
                            readCts.CancelAfter(TimeSpan.FromSeconds(45));

                            int read = await netStream.ReadAsync(buf.AsMemory(0, buf.Length), readCts.Token);
                            if (read == 0) break;

                            await fs.WriteAsync(buf.AsMemory(0, read), ct);
                            fileDone += read;
                            sessionBytes += read;
                            tickBytes += read;

                            if (tickSw.ElapsedMilliseconds >= 120)
                            {
                                double instSpeed = tickBytes / Math.Max(0.05, tickSw.Elapsed.TotalSeconds);
                                smoothSpeed = smoothSpeed <= 0 ? instSpeed : (smoothSpeed * 0.7 + instSpeed * 0.3);
                                tickSw.Restart();
                                tickBytes = 0;

                                long overallDone = baseCompleted + fileDone;
                                double? eta = smoothSpeed > 1024 && effectiveTotal > overallDone
                                    ? (effectiveTotal - overallDone) / smoothSpeed
                                    : null;

                                onProgress(new DownloadProgress(
                                    overallDone,
                                    effectiveTotal,
                                    smoothSpeed,
                                    eta,
                                    isResumed && sessionSw.Elapsed.TotalSeconds < 2 ? "Resuming download..." : "Downloading files...",
                                    safeName,
                                    assetIdx,
                                    assetCount));
                            }
                        }

                        await fs.FlushAsync(ct);
                    }

                    long finalDownloaded = new FileInfo(partPath).Length;
                    if (asset.Size > 0 && finalDownloaded != asset.Size)
                        throw new IOException($"Incomplete download ({finalDownloaded} / {asset.Size} bytes).");

                    await VerifyAndFinalizeAsync(asset, partPath, finalPath, baseCompleted + finalDownloaded, Math.Max(overallTotal, baseCompleted + finalDownloaded), assetIdx, assetCount, onProgress, ct);
                    return;
                }
                catch (OperationCanceledException) when (ct.IsCancellationRequested)
                {
                    throw;
                }
                catch (Exception ex) when (attempt < maxAttempts)
                {
                    lastError = ex;
                    int delaySec = attempt * 2;
                    onProgress(new DownloadProgress(
                        baseCompleted,
                        Math.Max(overallTotal, 1),
                        0, null,
                        $"Connection interrupted. Retrying ({attempt}/{maxAttempts - 1})...",
                        safeName,
                        assetIdx,
                        assetCount));
                    await Task.Delay(TimeSpan.FromSeconds(delaySec), ct);
                }
                catch (Exception ex)
                {
                    lastError = ex;
                }
            }

            throw new IOException(
                $"Download failed after {maxAttempts} attempts. Please check your internet connection and try again.\n({lastError?.Message})",
                lastError);
        }

        private static async Task VerifyAndFinalizeAsync(
            ReleaseAsset asset,
            string partPath,
            string finalPath,
            long overallDone,
            long overallTotal,
            int assetIdx,
            int assetCount,
            Action<DownloadProgress> onProgress,
            CancellationToken ct)
        {
            string safeName = Path.GetFileName(asset.Name);
            if (!string.IsNullOrWhiteSpace(asset.Sha256))
            {
                onProgress(new DownloadProgress(
                    overallDone,
                    Math.Max(overallTotal, 1),
                    0, null,
                    "Verifying download...",
                    safeName,
                    assetIdx,
                    assetCount));

                string actual = await ComputeSha256Async(partPath, ct);
                if (!actual.Equals(asset.Sha256.Trim(), StringComparison.OrdinalIgnoreCase))
                {
                    try { File.Delete(partPath); } catch { }
                    throw new InvalidDataException("Downloaded file check failed (file may be corrupted). Please try again.");
                }
            }

            File.Move(partPath, finalPath, overwrite: true);
        }

        public static async Task<string> ComputeSha256Async(string filePath, CancellationToken ct)
        {
            using var sha = SHA256.Create();
            await using var fs = new FileStream(filePath, FileMode.Open, FileAccess.Read, FileShare.Read, 1024 * 1024, useAsync: true);
            byte[] buf = new byte[1024 * 1024];
            int read;
            while ((read = await fs.ReadAsync(buf.AsMemory(0, buf.Length), ct)) > 0)
            {
                sha.TransformBlock(buf, 0, read, null, 0);
            }
            sha.TransformFinalBlock(Array.Empty<byte>(), 0, 0);
            return Convert.ToHexString(sha.Hash!).ToLowerInvariant();
        }

        public static string FormatBytes(long bytes)
        {
            const double kb = 1024.0;
            const double mb = kb * 1024.0;
            const double gb = mb * 1024.0;
            if (bytes >= gb) return $"{bytes / gb:F2} GB";
            if (bytes >= mb) return $"{bytes / mb:F0} MB";
            if (bytes >= kb) return $"{bytes / kb:F0} KB";
            return $"{bytes} B";
        }

        public static string FormatEta(double? seconds)
        {
            if (!seconds.HasValue || double.IsNaN(seconds.Value) || double.IsInfinity(seconds.Value) || seconds.Value < 1)
                return "";
            var ts = TimeSpan.FromSeconds(seconds.Value);
            if (ts.TotalHours >= 1) return $"~{(int)ts.TotalHours}h {ts.Minutes}m left";
            if (ts.TotalMinutes >= 1) return $"~{(int)ts.TotalMinutes}m {ts.Seconds}s left";
            return $"~{Math.Max(1, (int)ts.TotalSeconds)}s left";
        }
    }
}
