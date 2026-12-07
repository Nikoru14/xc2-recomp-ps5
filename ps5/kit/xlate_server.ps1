# XC2 Recomp for the PlayStation 5 - the shader translator as a server on the PC, for the console to use over the
# network while it plays (docs/ps5.md, "Shaders").
#
#   powershell -ExecutionPolicy Bypass -File xlate_server.ps1 -Translator "C:\...\xc2_xlate.exe" [-Port 41020]
#
# The console cannot run the translator (a .NET program) itself. With these two lines in /data/XC2/xc2.ini (this
# script prints them with the PC's addresses):
#
#   xlate = tcp://<this PC's address>:41020
#   xlate_id = <the translator's identity>
#
# each translation the game needs goes to this PC, which runs `xc2_xlate --serve` for each connection, as the game's
# Windows and Linux builds run it as a child process; the shader's code comes along with each request and the
# translated files go back with each answer. The console keeps every answer in /data/XC2/shader-cache, so a
# shader is translated once. Windows asks once whether PowerShell may accept connections: allow it on private networks.
# Stop with Ctrl+C.
#
# SPDX-License-Identifier: MIT
param(
    [string]$Translator = (Join-Path $PSScriptRoot "xc2_xlate.exe"),
    [int]$Port = 41020
)
$ErrorActionPreference = "Stop"
if (-not (Test-Path $Translator)) { throw "xc2_xlate.exe not found: $Translator (pass -Translator)" }
$Translator = (Resolve-Path $Translator).Path

# The identity the game keys its shader cache with (runtime/gfx_shader.c xlate_identity): xc2_xlate.id beside the
# translator when it is there, else the SHA-256 of the program
$idFile = [IO.Path]::ChangeExtension($Translator, ".id")
if (Test-Path $idFile) { $id = (Get-Content $idFile -Raw).Trim().Substring(0, 64).ToLower() }
else { $id = (Get-FileHash $Translator -Algorithm SHA256).Hash.ToLower() }

Add-Type -TypeDefinition @"
using System;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Sockets;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;

// Selection mode ("Select" in the window's title, entered by a click in the window) stops this process at its next
// write to the console, and the game then waits for shaders that do not come: QuickEdit, which a click turns into
// selection mode, is switched off for this window.
public static class ConsoleQuickEdit {
    [System.Runtime.InteropServices.DllImport("kernel32.dll")] static extern IntPtr GetStdHandle(int which);
    [System.Runtime.InteropServices.DllImport("kernel32.dll")] static extern bool GetConsoleMode(IntPtr h, out uint mode);
    [System.Runtime.InteropServices.DllImport("kernel32.dll")] static extern bool SetConsoleMode(IntPtr h, uint mode);
    public static bool Off() {
        IntPtr input = GetStdHandle(-10);   // STD_INPUT_HANDLE
        uint mode;
        if (!GetConsoleMode(input, out mode)) return false;
        return SetConsoleMode(input, (mode & ~0x40u) | 0x80u);   // ENABLE_QUICK_EDIT_MODE off, ENABLE_EXTENDED_FLAGS on
    }
}

// The console's side is runtime/platform/ps5.c (plat_child_*). Each request comes with the code file the translator
// reads; it is written into a folder of this connection's own, the request's two paths are pointed there, and the
// reply goes back with the .spv and .res.json the translator wrote:
//   console -> PC:  "XC2X <request bytes> <code bytes>\n" request code
//   PC -> console:  "XC2R <reply bytes> <spv bytes> <res bytes>\n" reply spv res
public static class XlateRelay {
    static string ReadLine(Stream s) {
        var b = new MemoryStream();
        int c;
        while ((c = s.ReadByte()) >= 0 && c != '\n') b.WriteByte((byte)c);
        if (c < 0 && b.Length == 0) return null;
        return Encoding.ASCII.GetString(b.ToArray());
    }

    static byte[] ReadExact(Stream s, long n) {
        var buf = new byte[n];
        long got = 0;
        while (got < n) {
            int k = s.Read(buf, (int)got, (int)Math.Min(n - got, 1 << 20));
            if (k <= 0) throw new IOException("the console closed the connection");
            got += k;
        }
        return buf;
    }

    static byte[] FileOrEmpty(string path) { return path != null && File.Exists(path) ? File.ReadAllBytes(path) : new byte[0]; }

    static void Serve(TcpClient client, string exe, int number) {
        client.NoDelay = true;
        string tmp = Path.Combine(Path.GetTempPath(), "xc2-xlate-ps5", number.ToString()).Replace('\\', '/');
        Directory.CreateDirectory(tmp);
        var info = new ProcessStartInfo(exe, "--serve");
        info.UseShellExecute = false;
        info.CreateNoWindow = true;
        info.RedirectStandardInput = true;
        info.RedirectStandardOutput = true;
        info.RedirectStandardError = true;
        var p = Process.Start(info);
        p.ErrorDataReceived += (s, e) => { };
        p.BeginErrorReadLine();
        var tin = p.StandardInput.BaseStream;
        var tout = new StreamReader(p.StandardOutput.BaseStream, new UTF8Encoding(false));
        var net = client.GetStream();
        int done = 0, failed = 0;
        try {
            while (true) {
                string head = ReadLine(net);
                if (head == null) break;
                string[] f = head.Split(' ');
                if (f.Length != 3 || f[0] != "XC2X") throw new IOException("not a request: " + head);
                string line = Encoding.UTF8.GetString(ReadExact(net, long.Parse(f[1])));
                byte[] code = ReadExact(net, long.Parse(f[2]));
                Match m = Regex.Match(line, "\"key\":\"([0-9a-fA-F]+)\"");
                string spv = null, res = null, codePath = null;
                if (m.Success) {
                    string key = m.Groups[1].Value;
                    if (code.Length > 0) {
                        codePath = tmp + "/" + key + ".code";
                        File.WriteAllBytes(codePath, code);
                        line = Regex.Replace(line, "\"code\":\"[^\"]*\"", "\"code\":\"" + codePath + "\"");
                    }
                    line = Regex.Replace(line, "\"out\":\"[^\"]*\"", "\"out\":\"" + tmp + "\"");
                    spv = tmp + "/" + key + ".spv";
                    res = tmp + "/" + key + ".res.json";
                }
                byte[] lb = Encoding.UTF8.GetBytes(line + "\n");
                tin.Write(lb, 0, lb.Length);
                tin.Flush();
                string reply = tout.ReadLine();
                if (reply == null) throw new IOException("the translator stopped");
                bool ok = reply.StartsWith("ok");
                byte[] sb = ok ? FileOrEmpty(spv) : new byte[0], jb = ok ? FileOrEmpty(res) : new byte[0];
                byte[] rb = Encoding.UTF8.GetBytes(reply);
                byte[] hb = Encoding.ASCII.GetBytes("XC2R " + rb.Length + " " + sb.Length + " " + jb.Length + "\n");
                net.Write(hb, 0, hb.Length);
                net.Write(rb, 0, rb.Length);
                net.Write(sb, 0, sb.Length);
                net.Write(jb, 0, jb.Length);
                net.Flush();
                foreach (string t in new string[] { codePath, spv, res })
                    if (t != null && File.Exists(t)) File.Delete(t);
                if (ok) done++; else { failed++; Console.WriteLine("connection " + number + ": " + reply); }
                if ((done + failed) % 25 == 0) Console.WriteLine("connection " + number + ": " + done + " translated, " + failed + " failed");
            }
        } catch (Exception e) {
            Console.WriteLine("connection " + number + ": " + e.Message);
        } finally {
            try { p.Kill(); } catch (Exception) { }
            client.Close();
            Console.WriteLine("connection " + number + " closed (" + done + " translated, " + failed + " failed)");
        }
    }

    public static void Run(string exe, int port) {
        var listener = new TcpListener(IPAddress.Any, port);
        listener.Start();
        int count = 0;
        while (true) {
            var client = listener.AcceptTcpClient();
            count++;
            Console.WriteLine("connection " + count + " from " + client.Client.RemoteEndPoint + ": translator started");
            int n = count;
            new Thread(() => Serve(client, exe, n)) { IsBackground = true }.Start();
        }
    }
}
"@

$addresses = Get-NetIPAddress -AddressFamily IPv4 -ErrorAction SilentlyContinue |
    Where-Object { $_.IPAddress -notlike "127.*" -and $_.IPAddress -notlike "169.254.*" -and $_.PrefixOrigin -ne "WellKnown" } |
    Select-Object -ExpandProperty IPAddress
if (-not [ConsoleQuickEdit]::Off()) { Write-Host "Do not click inside this window: a click pauses the server (press Esc to resume)." }
Write-Host "XC2 shader translator server: $Translator"
Write-Host "Put these two lines into /data/XC2/xc2.ini on the console (the address on the PS5's network):"
foreach ($a in $addresses) { Write-Host "  xlate = tcp://${a}:$Port" }
Write-Host "  xlate_id = $id"
Write-Host "Waiting for the console on port $Port (Ctrl+C stops)..."
[XlateRelay]::Run($Translator, $Port)
