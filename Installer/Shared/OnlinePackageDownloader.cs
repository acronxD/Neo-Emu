using System;
using System.Collections.Concurrent;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.Http;
using System.Net.Http.Headers;
using System.Net.Sockets;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.Json.Serialization;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32.SafeHandles;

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

        [JsonPropertyName("wallpaper_url")]
        public string? WallpaperUrl { get; set; }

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
        public const int ParallelStreams = 6;
        private const int ChunkSizeBytes = 4 * 1024 * 1024; // 4 MB dynamic work-stealing chunks
        private const long MinParallelFileSize = 8 * 1024 * 1024;
        private static int _ipRoundRobin;

        private static readonly JsonSerializerOptions JsonOpts = new()
        {
            PropertyNameCaseInsensitive = true,
            ReadCommentHandling = JsonCommentHandling.Skip,
            AllowTrailingCommas = true
        };

        private static HttpClient CreateClient(int maxConns = 12)
        {
            var handler = new SocketsHttpHandler
            {
                AllowAutoRedirect = true,
                MaxAutomaticRedirections = 10,
                MaxConnectionsPerServer = maxConns,
                AutomaticDecompression = DecompressionMethods.GZip | DecompressionMethods.Deflate,
                ConnectTimeout = TimeSpan.FromSeconds(15),
                PooledConnectionLifetime = TimeSpan.FromMinutes(5),
                ConnectCallback = ConnectWithHappyEyeballsAsync
            };
            var client = new HttpClient(handler)
            {
                Timeout = Timeout.InfiniteTimeSpan
            };
            client.DefaultRequestHeaders.UserAgent.ParseAdd($"NEO-RK14-Setup/{AppConstants.Version}");
            client.DefaultRequestHeaders.Accept.Add(new MediaTypeWithQualityHeaderValue("*/*"));
            return client;
        }

        /// <summary>
        /// Staggered parallel Happy-Eyeballs TCP connect across all resolved DNS IPs (IPv4 first),
        /// rotating starting IP across parallel connections to spread load across healthy CDN edges
        /// while instantly bypassing blackholed/dead IPs (e.g. Fastly 185.199.109.133).
        /// </summary>
        private static async ValueTask<Stream> ConnectWithHappyEyeballsAsync(
            SocketsHttpConnectionContext context,
            CancellationToken ct)
        {
            string host = context.DnsEndPoint.Host;
            int port = context.DnsEndPoint.Port;

            IPAddress[] allAddrs = await Dns.GetHostAddressesAsync(host, ct).ConfigureAwait(false);
            if (allAddrs.Length == 0)
                throw new SocketException((int)SocketError.HostNotFound);

            var ipv4 = allAddrs.Where(a => a.AddressFamily == AddressFamily.InterNetwork).ToArray();
            var ipv6 = allAddrs.Where(a => a.AddressFamily != AddressFamily.InterNetwork).ToArray();

            // Rotate IPv4 order across connections so parallel streams balance across all healthy CDN edges
            var orderedList = new List<IPAddress>(allAddrs.Length);
            if (ipv4.Length > 0)
            {
                int start = (int)((uint)Interlocked.Increment(ref _ipRoundRobin) % (uint)ipv4.Length);
                for (int i = 0; i < ipv4.Length; i++)
                    orderedList.Add(ipv4[(start + i) % ipv4.Length]);
            }
            orderedList.AddRange(ipv6);
            var ordered = orderedList.ToArray();

            if (ordered.Length == 1)
            {
                var sock = new Socket(ordered[0].AddressFamily, SocketType.Stream, ProtocolType.Tcp) { NoDelay = true };
                try
                {
                    await sock.ConnectAsync(ordered[0], port, ct).ConfigureAwait(false);
                    return new NetworkStream(sock, ownsSocket: true);
                }
                catch
                {
                    sock.Dispose();
                    throw;
                }
            }

            using var raceCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            var winnerTcs = new TaskCompletionSource<Socket>(TaskCreationOptions.RunContinuationsAsynchronously);
            int remaining = ordered.Length;
            Exception? lastError = null;

            async Task TryConnectAsync(IPAddress addr, int delayMs)
            {
                if (delayMs > 0)
                {
                    try
                    {
                        await Task.Delay(delayMs, raceCts.Token).ConfigureAwait(false);
                    }
                    catch (OperationCanceledException)
                    {
                        if (Interlocked.Decrement(ref remaining) == 0)
                            winnerTcs.TrySetException(Volatile.Read(ref lastError) ?? new OperationCanceledException(ct));
                        return;
                    }
                }

                var sock = new Socket(addr.AddressFamily, SocketType.Stream, ProtocolType.Tcp) { NoDelay = true };
                try
                {
                    using var attemptCts = CancellationTokenSource.CreateLinkedTokenSource(raceCts.Token);
                    attemptCts.CancelAfter(TimeSpan.FromSeconds(8));
                    await sock.ConnectAsync(addr, port, attemptCts.Token).ConfigureAwait(false);

                    if (winnerTcs.TrySetResult(sock))
                    {
                        raceCts.Cancel();
                        return;
                    }
                    sock.Dispose();
                }
                catch (Exception ex)
                {
                    sock.Dispose();
                    Volatile.Write(ref lastError, ex);
                    if (Interlocked.Decrement(ref remaining) == 0)
                        winnerTcs.TrySetException(ex);
                }
            }

            var tasks = new Task[ordered.Length];
            for (int i = 0; i < ordered.Length; i++)
                tasks[i] = TryConnectAsync(ordered[i], i * 150);

            Socket winner;
            try
            {
                winner = await winnerTcs.Task.ConfigureAwait(false);
            }
            catch
            {
                raceCts.Cancel();
                try { await Task.WhenAll(tasks).ConfigureAwait(false); } catch { }
                throw;
            }

            _ = Task.WhenAll(tasks).ContinueWith(t => { _ = t.Exception; }, TaskContinuationOptions.OnlyOnFaulted);
            return new NetworkStream(winner, ownsSocket: true);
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

            using var client = CreateClient(4);
            const int maxAttempts = 3;
            Exception? lastEx = null;

            for (int attempt = 1; attempt <= maxAttempts; attempt++)
            {
                ct.ThrowIfCancellationRequested();
                using var reqCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
                reqCts.CancelAfter(TimeSpan.FromSeconds(20));

                HttpResponseMessage resp;
                try
                {
                    resp = await client.GetAsync(manifestUri, HttpCompletionOption.ResponseContentRead, reqCts.Token);
                }
                catch (OperationCanceledException) when (ct.IsCancellationRequested)
                {
                    throw;
                }
                catch (Exception ex) when (attempt < maxAttempts)
                {
                    lastEx = ex;
                    await Task.Delay(TimeSpan.FromSeconds(attempt), ct);
                    continue;
                }
                catch (OperationCanceledException)
                {
                    throw new IOException("Could not reach GitHub. Please check your internet connection and try again.");
                }
                catch (HttpRequestException ex)
                {
                    throw new IOException($"Unable to connect to the download server ({ex.Message}). Check your internet connection and try again.", ex);
                }

                using (resp)
                {
                    if (resp.StatusCode == HttpStatusCode.NotFound)
                        throw new IOException("Release package was not found on GitHub. Make sure the release is published with manifest.json.");
                    if (!resp.IsSuccessStatusCode)
                    {
                        if (attempt < maxAttempts && (int)resp.StatusCode >= 500)
                        {
                            await Task.Delay(TimeSpan.FromSeconds(attempt), ct);
                            continue;
                        }
                        throw new IOException($"Download server returned an error ({(int)resp.StatusCode}). Please try again later.");
                    }

                    string json = await resp.Content.ReadAsStringAsync(reqCts.Token);
                    var manifest = JsonSerializer.Deserialize<ReleaseManifest>(json, JsonOpts)
                        ?? throw new InvalidDataException("Release manifest is empty or invalid.");

                    if (manifest.Assets == null || manifest.Assets.Count == 0)
                        throw new InvalidDataException("Release manifest does not list any downloadable files.");

                    // Resolve relative URLs against the original manifest request directory
                    // (not the final CDN redirect host like release-assets.githubusercontent.com).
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

            throw new IOException("Could not reach GitHub. Please check your internet connection and try again.", lastEx);
        }

        public static async Task<List<DownloadedAsset>> DownloadAllAsync(
            ReleaseManifest manifest,
            string cacheDir,
            Action<DownloadProgress> onProgress,
            CancellationToken ct)
        {
            Directory.CreateDirectory(cacheDir);
            using var client = CreateClient(ParallelStreams + 4);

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
                string statePath = finalPath + ".chunks";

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

                // Probe whether server supports Range (206) and resolve final CDN URL
                var probe = await ProbeRangeSupportAsync(client, asset, ct);
                long assetSize = asset.Size > 0 ? asset.Size : probe.TotalLength;
                long effectiveTotal = Math.Max(totalExpected, completedBeforeCurrent + assetSize);

                if (probe.SupportsRange && assetSize >= MinParallelFileSize)
                {
                    await DownloadParallelChunkedAsync(
                        client,
                        asset,
                        probe.ResolvedUrl,
                        assetSize,
                        partPath,
                        statePath,
                        finalPath,
                        completedBeforeCurrent,
                        effectiveTotal,
                        idx + 1,
                        manifest.Assets.Count,
                        onProgress,
                        ct);
                }
                else
                {
                    await DownloadSingleWithResumeAsync(
                        client,
                        asset,
                        partPath,
                        finalPath,
                        completedBeforeCurrent,
                        effectiveTotal,
                        idx + 1,
                        manifest.Assets.Count,
                        onProgress,
                        ct);
                }

                long finalLen = new FileInfo(finalPath).Length;
                completedBeforeCurrent += finalLen;
                results.Add(new DownloadedAsset(asset, finalPath));
            }

            return results;
        }

        private readonly record struct RangeProbeResult(bool SupportsRange, long TotalLength, string ResolvedUrl);

        private static async Task<RangeProbeResult> ProbeRangeSupportAsync(
            HttpClient client,
            ReleaseAsset asset,
            CancellationToken ct)
        {
            for (int attempt = 1; attempt <= 3; attempt++)
            {
                ct.ThrowIfCancellationRequested();
                try
                {
                    using var req = new HttpRequestMessage(HttpMethod.Get, asset.Url);
                    req.Headers.Range = new RangeHeaderValue(0, 0);
                    using var cts = CancellationTokenSource.CreateLinkedTokenSource(ct);
                    cts.CancelAfter(TimeSpan.FromSeconds(20));

                    using var resp = await client.SendAsync(req, HttpCompletionOption.ResponseHeadersRead, cts.Token);
                    if (resp.StatusCode == HttpStatusCode.PartialContent)
                    {
                        long len = resp.Content.Headers.ContentRange?.Length ?? asset.Size;
                        string resolved = resp.RequestMessage?.RequestUri?.AbsoluteUri ?? asset.Url;
                        return new RangeProbeResult(len > 0, len, resolved);
                    }
                    if (resp.IsSuccessStatusCode)
                    {
                        long len = resp.Content.Headers.ContentLength ?? asset.Size;
                        string resolved = resp.RequestMessage?.RequestUri?.AbsoluteUri ?? asset.Url;
                        return new RangeProbeResult(false, len, resolved);
                    }
                }
                catch (OperationCanceledException) when (ct.IsCancellationRequested)
                {
                    throw;
                }
                catch
                {
                    if (attempt < 3)
                        await Task.Delay(TimeSpan.FromSeconds(attempt), ct);
                }
            }

            return new RangeProbeResult(false, asset.Size, asset.Url);
        }

        // ---------------- 6-Stream Parallel Dynamic-Chunk Downloader ----------------

        private static readonly byte[] ChunkStateMagic = Encoding.ASCII.GetBytes("NEOC1");

        private static bool[] LoadOrInitChunkBitmap(string statePath, string partPath, long fileSize, int chunkSize, int chunkCount)
        {
            var done = new bool[chunkCount];
            try
            {
                if (File.Exists(statePath) && File.Exists(partPath) && new FileInfo(partPath).Length == fileSize)
                {
                    byte[] raw = File.ReadAllBytes(statePath);
                    int headerLen = ChunkStateMagic.Length + 8 + 4 + 4;
                    if (raw.Length == headerLen + chunkCount &&
                        raw.AsSpan(0, ChunkStateMagic.Length).SequenceEqual(ChunkStateMagic))
                    {
                        long savedSize = BitConverter.ToInt64(raw, 5);
                        int savedChunkSize = BitConverter.ToInt32(raw, 13);
                        int savedCount = BitConverter.ToInt32(raw, 17);
                        if (savedSize == fileSize && savedChunkSize == chunkSize && savedCount == chunkCount)
                        {
                            for (int i = 0; i < chunkCount; i++)
                                done[i] = raw[headerLen + i] != 0;
                            return done;
                        }
                    }
                }
            }
            catch { }

            // Clean any stale partial/state file from a previous non-chunked or mismatched download
            try { if (File.Exists(statePath)) File.Delete(statePath); } catch { }
            return done;
        }

        private static void SaveChunkBitmap(string statePath, long fileSize, int chunkSize, bool[] done)
        {
            try
            {
                int headerLen = ChunkStateMagic.Length + 8 + 4 + 4;
                byte[] buf = new byte[headerLen + done.Length];
                Buffer.BlockCopy(ChunkStateMagic, 0, buf, 0, ChunkStateMagic.Length);
                BitConverter.TryWriteBytes(buf.AsSpan(5, 8), fileSize);
                BitConverter.TryWriteBytes(buf.AsSpan(13, 4), chunkSize);
                BitConverter.TryWriteBytes(buf.AsSpan(17, 4), done.Length);
                for (int i = 0; i < done.Length; i++)
                    buf[headerLen + i] = done[i] ? (byte)1 : (byte)0;

                string tmp = statePath + ".tmp";
                File.WriteAllBytes(tmp, buf);
                File.Move(tmp, statePath, overwrite: true);
            }
            catch { }
        }

        private static async Task DownloadParallelChunkedAsync(
            HttpClient client,
            ReleaseAsset asset,
            string initialResolvedUrl,
            long fileSize,
            string partPath,
            string statePath,
            string finalPath,
            long baseCompleted,
            long overallTotal,
            int assetIdx,
            int assetCount,
            Action<DownloadProgress> onProgress,
            CancellationToken ct)
        {
            string safeName = Path.GetFileName(asset.Name);
            int chunkCount = (int)((fileSize + ChunkSizeBytes - 1) / ChunkSizeBytes);
            bool[] chunkDone = LoadOrInitChunkBitmap(statePath, partPath, fileSize, ChunkSizeBytes, chunkCount);

            long GetChunkLength(int idx)
            {
                long start = (long)idx * ChunkSizeBytes;
                return Math.Min(ChunkSizeBytes, fileSize - start);
            }

            long alreadyDoneBytes = 0;
            var pendingQueue = new ConcurrentQueue<int>();
            for (int i = 0; i < chunkCount; i++)
            {
                if (chunkDone[i])
                    alreadyDoneBytes += GetChunkLength(i);
                else
                    pendingQueue.Enqueue(i);
            }

            bool isResuming = alreadyDoneBytes > 0 && pendingQueue.Count > 0;
            if (pendingQueue.IsEmpty)
            {
                await VerifyAndFinalizeAsync(
                    asset, partPath, statePath, finalPath,
                    baseCompleted + fileSize, Math.Max(overallTotal, baseCompleted + fileSize),
                    assetIdx, assetCount, onProgress, ct);
                return;
            }

            // Pre-allocate target .part file once (if not already matching fileSize)
            using (var initFs = new FileStream(partPath, FileMode.OpenOrCreate, FileAccess.Write, FileShare.ReadWrite))
            {
                if (initFs.Length != fileSize)
                    initFs.SetLength(fileSize);
            }
            SaveChunkBitmap(statePath, fileSize, ChunkSizeBytes, chunkDone);

            // Thread-safe signed CDN URL holder (auto-refreshes every 20 min or on 403/410)
            string currentUrl = initialResolvedUrl;
            DateTime urlResolvedAt = DateTime.UtcNow;
            var urlRefreshLock = new SemaphoreSlim(1, 1);

            async Task<string> GetActiveUrlAsync(bool forceRefresh, CancellationToken token)
            {
                if (!forceRefresh && (DateTime.UtcNow - urlResolvedAt).TotalMinutes < 20)
                    return Volatile.Read(ref currentUrl);

                await urlRefreshLock.WaitAsync(token).ConfigureAwait(false);
                try
                {
                    if (!forceRefresh && (DateTime.UtcNow - urlResolvedAt).TotalMinutes < 20)
                        return currentUrl;
                    var p = await ProbeRangeSupportAsync(client, asset, token).ConfigureAwait(false);
                    currentUrl = string.IsNullOrWhiteSpace(p.ResolvedUrl) ? asset.Url : p.ResolvedUrl;
                    urlResolvedAt = DateTime.UtcNow;
                    return currentUrl;
                }
                finally
                {
                    urlRefreshLock.Release();
                }
            }

            long liveFileBytes = alreadyDoneBytes;
            var stateLock = new object();
            int workerCount = Math.Min(ParallelStreams, pendingQueue.Count);

            using var failCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            var workToken = failCts.Token;

            // Smooth 2.5-second sliding window progress reporter
            var progressSw = Stopwatch.StartNew();
            var window = new Queue<(double TimeSec, long Bytes)>();
            window.Enqueue((0.0, alreadyDoneBytes));

            using var reporterCts = CancellationTokenSource.CreateLinkedTokenSource(workToken);
            var reporterTask = Task.Run(async () =>
            {
                long effTotal = Math.Max(overallTotal, baseCompleted + fileSize);
                while (!reporterCts.Token.IsCancellationRequested)
                {
                    try { await Task.Delay(250, reporterCts.Token).ConfigureAwait(false); }
                    catch (OperationCanceledException) { break; }

                    double nowSec = progressSw.Elapsed.TotalSeconds;
                    long curBytes = Math.Clamp(Volatile.Read(ref liveFileBytes), 0, fileSize);
                    window.Enqueue((nowSec, curBytes));

                    while (window.Count > 2 && nowSec - window.Peek().TimeSec > 2.5)
                        window.Dequeue();

                    var oldest = window.Peek();
                    double dt = nowSec - oldest.TimeSec;
                    double speed = dt > 0.25 ? Math.Max(0, (curBytes - oldest.Bytes) / dt) : 0;

                    long overallDone = baseCompleted + curBytes;
                    double? eta = speed > 1024 && effTotal > overallDone
                        ? (effTotal - overallDone) / speed
                        : null;

                    string status = isResuming && nowSec < 2.0
                        ? "Resuming download..."
                        : $"Downloading ({workerCount}× parallel)...";

                    onProgress(new DownloadProgress(
                        overallDone, effTotal, speed, eta, status, safeName, assetIdx, assetCount));
                }
            }, CancellationToken.None);

            // Open a single overlapped SafeFileHandle for lock-free concurrent RandomAccess.WriteAsync
            using SafeFileHandle handle = File.OpenHandle(
                partPath,
                FileMode.Open,
                FileAccess.Write,
                FileShare.ReadWrite,
                FileOptions.Asynchronous | FileOptions.RandomAccess);

            try
            {
                var workers = new Task[workerCount];
                for (int w = 0; w < workerCount; w++)
                {
                    workers[w] = Task.Run(async () =>
                    {
                        byte[] buf = new byte[256 * 1024];

                        while (pendingQueue.TryDequeue(out int chunkIdx))
                        {
                            workToken.ThrowIfCancellationRequested();
                            long chunkStart = (long)chunkIdx * ChunkSizeBytes;
                            long chunkLen = GetChunkLength(chunkIdx);
                            long chunkEnd = chunkStart + chunkLen - 1;

                            const int maxChunkAttempts = 5;
                            Exception? chunkErr = null;
                            bool chunkOk = false;

                            for (int attempt = 1; attempt <= maxChunkAttempts; attempt++)
                            {
                                workToken.ThrowIfCancellationRequested();
                                long writtenThisAttempt = 0;
                                try
                                {
                                    bool forceRefresh = attempt >= 3;
                                    string targetUrl = await GetActiveUrlAsync(forceRefresh, workToken).ConfigureAwait(false);

                                    using var req = new HttpRequestMessage(HttpMethod.Get, targetUrl);
                                    req.Headers.Range = new RangeHeaderValue(chunkStart, chunkEnd);

                                    using var hdrCts = CancellationTokenSource.CreateLinkedTokenSource(workToken);
                                    hdrCts.CancelAfter(TimeSpan.FromSeconds(25));

                                    using var resp = await client.SendAsync(req, HttpCompletionOption.ResponseHeadersRead, hdrCts.Token).ConfigureAwait(false);

                                    if (resp.StatusCode is HttpStatusCode.Forbidden or HttpStatusCode.Unauthorized or HttpStatusCode.Gone)
                                    {
                                        await GetActiveUrlAsync(forceRefresh: true, workToken).ConfigureAwait(false);
                                        throw new IOException($"Signed URL expired ({(int)resp.StatusCode}), refreshing.");
                                    }

                                    if (resp.StatusCode != HttpStatusCode.PartialContent)
                                        throw new IOException($"Expected 206 Partial Content for chunk {chunkIdx}, got {(int)resp.StatusCode}.");

                                    await using var netStream = await resp.Content.ReadAsStreamAsync(workToken).ConfigureAwait(false);

                                    while (writtenThisAttempt < chunkLen)
                                    {
                                        int want = (int)Math.Min(buf.Length, chunkLen - writtenThisAttempt);
                                        using var readCts = CancellationTokenSource.CreateLinkedTokenSource(workToken);
                                        readCts.CancelAfter(TimeSpan.FromSeconds(25));

                                        int read = await netStream.ReadAsync(buf.AsMemory(0, want), readCts.Token).ConfigureAwait(false);
                                        if (read == 0) break;

                                        await RandomAccess.WriteAsync(
                                            handle,
                                            buf.AsMemory(0, read),
                                            chunkStart + writtenThisAttempt,
                                            workToken).ConfigureAwait(false);

                                        writtenThisAttempt += read;
                                        Interlocked.Add(ref liveFileBytes, read);
                                    }

                                    if (writtenThisAttempt != chunkLen)
                                        throw new IOException($"Short chunk {chunkIdx} ({writtenThisAttempt}/{chunkLen} bytes).");

                                    lock (stateLock)
                                    {
                                        chunkDone[chunkIdx] = true;
                                        SaveChunkBitmap(statePath, fileSize, ChunkSizeBytes, chunkDone);
                                    }
                                    chunkOk = true;
                                    break;
                                }
                                catch (OperationCanceledException) when (ct.IsCancellationRequested || workToken.IsCancellationRequested)
                                {
                                    if (writtenThisAttempt > 0)
                                        Interlocked.Add(ref liveFileBytes, -writtenThisAttempt);
                                    throw;
                                }
                                catch (Exception ex)
                                {
                                    if (writtenThisAttempt > 0)
                                        Interlocked.Add(ref liveFileBytes, -writtenThisAttempt);
                                    chunkErr = ex;
                                    if (attempt < maxChunkAttempts)
                                        await Task.Delay(TimeSpan.FromSeconds(Math.Min(6, attempt * 1.5)), workToken).ConfigureAwait(false);
                                }
                            }

                            if (!chunkOk)
                            {
                                failCts.Cancel();
                                throw new IOException($"Chunk download failed after {maxChunkAttempts} retries ({chunkErr?.Message}).", chunkErr);
                            }
                        }
                    }, CancellationToken.None);
                }

                await Task.WhenAll(workers).ConfigureAwait(false);
            }
            finally
            {
                reporterCts.Cancel();
                try { await reporterTask.ConfigureAwait(false); } catch { }
            }

            // Ensure OS file handle is closed before hashing & renaming
            handle.Dispose();

            await VerifyAndFinalizeAsync(
                asset, partPath, statePath, finalPath,
                baseCompleted + fileSize, Math.Max(overallTotal, baseCompleted + fileSize),
                assetIdx, assetCount, onProgress, ct);
        }

        // ---------------- Single-Stream Fallback Downloader (small files / non-Range servers) ----------------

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

                    if (asset.Size > 0 && existingPartLen == asset.Size)
                    {
                        await VerifyAndFinalizeAsync(asset, partPath, null, finalPath, baseCompleted + existingPartLen, Math.Max(overallTotal, baseCompleted + existingPartLen), assetIdx, assetCount, onProgress, ct);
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
                        byte[] buf = new byte[256 * 1024];
                        long fileDone = fileOffset;
                        var sw = Stopwatch.StartNew();
                        var window = new Queue<(double TimeSec, long Bytes)>();
                        window.Enqueue((0.0, fileDone));
                        double lastEmit = 0;

                        while (true)
                        {
                            using var readCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
                            readCts.CancelAfter(TimeSpan.FromSeconds(35));

                            int read = await netStream.ReadAsync(buf.AsMemory(0, buf.Length), readCts.Token);
                            if (read == 0) break;

                            await fs.WriteAsync(buf.AsMemory(0, read), ct);
                            fileDone += read;

                            double nowSec = sw.Elapsed.TotalSeconds;
                            if (nowSec - lastEmit >= 0.25)
                            {
                                lastEmit = nowSec;
                                window.Enqueue((nowSec, fileDone));
                                while (window.Count > 2 && nowSec - window.Peek().TimeSec > 2.5)
                                    window.Dequeue();

                                var oldest = window.Peek();
                                double dt = nowSec - oldest.TimeSec;
                                double speed = dt > 0.25 ? Math.Max(0, (fileDone - oldest.Bytes) / dt) : 0;

                                long overallDone = baseCompleted + fileDone;
                                double? eta = speed > 1024 && effectiveTotal > overallDone
                                    ? (effectiveTotal - overallDone) / speed
                                    : null;

                                onProgress(new DownloadProgress(
                                    overallDone,
                                    effectiveTotal,
                                    speed,
                                    eta,
                                    isResumed && nowSec < 2 ? "Resuming download..." : "Downloading files...",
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

                    await VerifyAndFinalizeAsync(asset, partPath, null, finalPath, baseCompleted + finalDownloaded, Math.Max(overallTotal, baseCompleted + finalDownloaded), assetIdx, assetCount, onProgress, ct);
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
            string? statePath,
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
                    try { if (!string.IsNullOrEmpty(statePath)) File.Delete(statePath); } catch { }
                    throw new InvalidDataException("Downloaded file check failed (file may be corrupted). Please try again.");
                }
            }

            File.Move(partPath, finalPath, overwrite: true);
            try { if (!string.IsNullOrEmpty(statePath) && File.Exists(statePath)) File.Delete(statePath); } catch { }
        }

        /// <summary>
        /// Best-effort fetch of the latest default wallpaper directly from GitHub (main branch or
        /// manifest wallpaper_url) so swapping Installer/assets/default_wallpaper.jpg on GitHub
        /// takes effect on every new online install without repacking Payload.zip.
        /// Silently returns false if offline or invalid so the bundled wallpaper remains intact.
        /// </summary>
        public static async Task<bool> TryFetchLatestWallpaperAsync(
            string manifestUrl,
            ReleaseManifest? manifest,
            string destWallpaperPath,
            CancellationToken ct)
        {
            try
            {
                string? wpUrl = !string.IsNullOrWhiteSpace(manifest?.WallpaperUrl)
                    ? manifest!.WallpaperUrl!.Trim()
                    : TryBuildRawWallpaperUrl(manifestUrl);

                if (string.IsNullOrWhiteSpace(wpUrl))
                    return false;

                using var client = CreateClient(4);
                using var reqCts = CancellationTokenSource.CreateLinkedTokenSource(ct);
                reqCts.CancelAfter(TimeSpan.FromSeconds(12));

                using var resp = await client.GetAsync(wpUrl, HttpCompletionOption.ResponseContentRead, reqCts.Token);
                if (!resp.IsSuccessStatusCode)
                    return false;

                byte[] data = await resp.Content.ReadAsByteArrayAsync(reqCts.Token);
                if (data.Length < 4096 || data.Length > 25 * 1024 * 1024)
                    return false;

                bool isJpg = data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF;
                bool isPng = data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4E && data[3] == 0x47;
                bool isWebp = data.Length >= 12 &&
                              data[0] == (byte)'R' && data[1] == (byte)'I' && data[2] == (byte)'F' && data[3] == (byte)'F' &&
                              data[8] == (byte)'W' && data[9] == (byte)'E' && data[10] == (byte)'B' && data[11] == (byte)'P';
                if (!isJpg && !isPng && !isWebp)
                    return false;

                Directory.CreateDirectory(Path.GetDirectoryName(destWallpaperPath)!);
                string tmp = destWallpaperPath + ".tmp";
                await File.WriteAllBytesAsync(tmp, data, reqCts.Token);
                File.Move(tmp, destWallpaperPath, overwrite: true);
                return true;
            }
            catch
            {
                return false;
            }
        }

        private static string? TryBuildRawWallpaperUrl(string manifestUrl)
        {
            if (Uri.TryCreate(manifestUrl, UriKind.Absolute, out var uri) &&
                uri.Host.Equals("github.com", StringComparison.OrdinalIgnoreCase))
            {
                var segs = uri.AbsolutePath.Split('/', StringSplitOptions.RemoveEmptyEntries);
                if (segs.Length >= 2)
                    return $"https://raw.githubusercontent.com/{segs[0]}/{segs[1]}/main/Installer/assets/default_wallpaper.jpg";
            }

            if (!AppConstants.IsPlaceholderRepo(AppConstants.DefaultGitHubRepo))
                return $"https://raw.githubusercontent.com/{AppConstants.DefaultGitHubRepo.Trim().Trim('/')}/main/Installer/assets/default_wallpaper.jpg";

            return null;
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
