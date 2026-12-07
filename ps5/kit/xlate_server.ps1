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
# Windows and Linux builds run it as a child process. The console keeps every answer in /data/XC2/shader-cache, so a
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
using System.Net;
using System.Net.Sockets;
using System.IO;
using System.Threading;

public static class XlateRelay {
    // Bytes one way until either end closes; flushed after every read, so a request line is never held back.
    static void Pump(Stream from, Stream to, Action done) {
        var buf = new byte[65536];
        try {
            int n;
            while ((n = from.Read(buf, 0, buf.Length)) > 0) { to.Write(buf, 0, n); to.Flush(); }
        } catch (Exception) { }
        done();
    }

    static void Serve(TcpClient client, string exe, int number) {
        client.NoDelay = true;
        var info = new ProcessStartInfo(exe, "--serve");
        info.UseShellExecute = false;
        info.CreateNoWindow = true;
        info.RedirectStandardInput = true;
        info.RedirectStandardOutput = true;
        info.RedirectStandardError = true;
        var p = Process.Start(info);
        p.ErrorDataReceived += (s, e) => { };   // the translator's own messages: not the console's business
        p.BeginErrorReadLine();
        var net = client.GetStream();
        int open = 2;
        Action done = () => {
            if (Interlocked.Decrement(ref open) == 0) {
                try { p.Kill(); } catch (Exception) { }
                client.Close();
                Console.WriteLine("connection " + number + " closed");
            }
        };
        new Thread(() => Pump(net, p.StandardInput.BaseStream, () => { try { p.StandardInput.Close(); } catch (Exception) { } done(); })) { IsBackground = true }.Start();
        new Thread(() => Pump(p.StandardOutput.BaseStream, net, () => { try { client.Close(); } catch (Exception) { } done(); })) { IsBackground = true }.Start();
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
Write-Host "XC2 shader translator server: $Translator"
Write-Host "Put these two lines into /data/XC2/xc2.ini on the console (the address on the PS5's network):"
foreach ($a in $addresses) { Write-Host "  xlate = tcp://${a}:$Port" }
Write-Host "  xlate_id = $id"
Write-Host "Waiting for the console on port $Port (Ctrl+C stops)..."
[XlateRelay]::Run($Translator, $Port)
