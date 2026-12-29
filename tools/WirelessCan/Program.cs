using System.Net.Http.Headers;
using System.Net.Http.Json;
using System.Net.WebSockets;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Text.Json;
using WirelessCan;

if (args is ["--self-test"])
{
    byte[] data = new byte[88];
    "T2C1"u8.CopyTo(data);
    data[4] = 64;
    data[6] = 1;
    data[8] = 3;
    Convert.FromHexString("40E2010000000000563412000200030301AAFE0000000000").CopyTo(data, 64);
    var row = new CanRecord(data.AsSpan(64));
    if (Header.Parse(data).Cursor != 3 || row.Bus != 'B' || row.Kind != "rx" || row.Microseconds != 123456 ||
        row.Id != 0x123456 || !row.Extended || row.Remote || row.Sequence != 2 || row.Dlc != 3 ||
        Convert.ToHexString(row.Data) != "01AAFE") throw new InvalidDataException();
    Console.WriteLine("T2C1 test vector passed");
    return 0;
}
if (args.Length is < 2 or > 5)
{
    Console.Error.WriteLine("WirelessCan <host> <new.csv> [both|A|B] [seconds or 0] [certificate.pem]");
    return 2;
}

var bus = (args.Length > 2 ? args[2].ToUpperInvariant() : "BOTH") switch
{
    "A" => 0, "B" => 1, "BOTH" => -1, _ => throw new ArgumentException("Expected both, A or B")
};
var duration = args.Length > 3 ? uint.Parse(args[3]) : 0;
var host = new Uri($"https://{args[0]}/");
using var pin = X509Certificate2.CreateFromPem(File.ReadAllText(args.Length > 4 ? args[4] : ".local/cert.pem"));
bool MatchesPin(X509Certificate? cert) => cert != null && pin.RawData.AsSpan().SequenceEqual(cert.GetRawCertData());
using var http = new HttpClient(new HttpClientHandler
{
    AllowAutoRedirect = false,
    UseProxy = false,
    ServerCertificateCustomValidationCallback = (_, cert, _, _) => MatchesPin(cert)
}) { BaseAddress = host, Timeout = TimeSpan.FromSeconds(10) };
if (File.Exists(args[1])) throw new IOException("Choose a new CSV filename");
Console.Write("Administrator password: ");
var password = new StringBuilder();
while (true)
{
    var k = Console.ReadKey(true);
    if (k.Key == ConsoleKey.Enter) break;
    if (k.Key == ConsoleKey.Backspace && password.Length > 0) password.Length--;
    else if (!char.IsControl(k.KeyChar)) password.Append(k.KeyChar);
}
Console.WriteLine();
// ESP-IDF reads Content-Length. JsonContent may use chunked transfer encoding.
static StringContent Json(object value) => new(JsonSerializer.Serialize(value), Encoding.UTF8, "application/json");
using var reply = await http.PostAsync("api/v1/login", Json(new { password = password.ToString() }));
password.Clear();
if (!reply.IsSuccessStatusCode)
{
    Console.Error.WriteLine($"Login failed ({(int)reply.StatusCode})");
    return 1;
}
var login = await reply.Content.ReadFromJsonAsync<JsonElement>();
var token = login.GetProperty("token").GetString();
http.DefaultRequestHeaders.Authorization = new AuthenticationHeaderValue("Bearer", token);
using var stop = new CancellationTokenSource();
Console.CancelKeyPress += (_, e) => { e.Cancel = true; stop.Cancel(); };
Header? previous = null;
ulong frames = 0, lost = 0, lastFlush = 0;
int retries = 0;
try
{
    using var file = new StreamWriter(new FileStream(args[1], FileMode.CreateNew, FileAccess.Write, FileShare.Read));
    file.WriteLine("frame_us,bus,kind,id,extended,rtr,dlc,data,seq16,ring_lost_total,boot,device_lost_a,device_lost_b,overruns_a,overruns_b,gaps_a,gaps_b");
    if (duration != 0) stop.CancelAfter(TimeSpan.FromSeconds(duration));
    while (!stop.IsCancellationRequested)
    {
        using var ws = new ClientWebSocket();
        ws.Options.RemoteCertificateValidationCallback = (_, cert, _, _) => MatchesPin(cert);
        ws.Options.Proxy = null;
        ws.Options.KeepAliveInterval = Timeout.InfiniteTimeSpan;
        using var timeout = CancellationTokenSource.CreateLinkedTokenSource(stop.Token);
        try
        {
            timeout.CancelAfter(TimeSpan.FromSeconds(8));
            await ws.ConnectAsync(new UriBuilder(host) { Scheme = "wss", Path = "/capture" }.Uri, timeout.Token);
            var request = new Dictionary<string, object?> { ["token"] = token, ["bus"] = bus };
            if (previous is Header last)
            {
                request["boot"] = last.Boot;
                request["cursor"] = last.Cursor;
            }
            await ws.SendAsync(JsonSerializer.SerializeToUtf8Bytes(request).AsMemory(),
                WebSocketMessageType.Text, true, timeout.Token);
            var buffer = new byte[4096];
            while (!stop.IsCancellationRequested)
            {
                timeout.CancelAfter(TimeSpan.FromSeconds(6));
                int n = 0;
                ValueWebSocketReceiveResult result;
                do
                {
                    if (n == buffer.Length) throw new InvalidDataException("Oversized capture packet");
                    result = await ws.ReceiveAsync(buffer.AsMemory(n), timeout.Token);
                    if (result.MessageType == WebSocketMessageType.Close) throw new WebSocketException("Closed");
                    n += result.Count;
                } while (!result.EndOfMessage);
                if (result.MessageType == WebSocketMessageType.Text)
                    throw new InvalidDataException("Recorder refused subscription: " + Encoding.UTF8.GetString(buffer, 0, n));
                var h = Header.Parse(buffer.AsSpan(0, n));
                if (previous is Header prior && (h.Boot != prior.Boot || h.Cursor < prior.Cursor))
                    throw new InvalidDataException("Capture reset");
                lost += h.Lost;
                for (int i = 64; i < n; i += 24)
                {
                    var r = new CanRecord(buffer.AsSpan(i, 24));
                    file.WriteLine($"{r.Microseconds},{r.Bus},{r.Kind},0x{r.Id:X},{(r.Extended ? 1 : 0)},{(r.Remote ? 1 : 0)},{r.Dlc},{Convert.ToHexString(r.Data)},{r.Sequence},{lost},{h.Boot},{h.LostA},{h.LostB},{h.OverrunA},{h.OverrunB},{h.GapsA},{h.GapsB}");
                    frames++;
                }
                if (!previous.HasValue || h.UptimeUs - lastFlush >= 1000000 || h.Lost > 0)
                {
                    file.Flush();
                    Console.WriteLine($"Boot {h.Boot} · {frames} records · {lost} overwritten · gaps A/B {h.GapsA}/{h.GapsB}");
                    lastFlush = h.UptimeUs;
                }
                retries = 0;
                previous = h;
            }
        }
        catch (Exception ex) when (ex is WebSocketException or OperationCanceledException)
        {
            if (stop.IsCancellationRequested) break;
            if (++retries > 5) throw;
            Console.Error.WriteLine($"Reconnect {retries}/5 · {ex.Message}");
            await Task.Delay(TimeSpan.FromSeconds(1));
        }
    }
    Console.WriteLine($"Stopped · {frames} records · {lost} overwritten");
    return previous.HasValue ? 0 : 1;
}
catch (Exception ex)
{
    Console.Error.WriteLine(ex.Message);
    return 1;
}
finally
{
    try { using var logout = await http.PostAsync("api/v1/logout", Json(new { })); }
    catch (HttpRequestException) { }
    catch (TaskCanceledException) { }
}
