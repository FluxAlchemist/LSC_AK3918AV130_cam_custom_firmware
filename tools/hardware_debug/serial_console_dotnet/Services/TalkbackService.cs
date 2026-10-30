using System;
using System.Collections.Generic;
using System.Net.Sockets;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using NAudio.Codecs;
using NAudio.Wave;

namespace serial_console_dotnet.Services
{
    /// <summary>
    /// Push-to-talk: PC microphone -> camera speaker over ak_rtsp's ONVIF
    /// audio backchannel (same flow as private/tools/talk_test.py):
    /// DESCRIBE/SETUP streamid=2/PLAY with "Require: www.onvif.org/ver20/backchannel",
    /// then G.711 mu-law RTP (PT 0, 20 ms packets) interleaved on TCP channel 4.
    ///
    /// ak_rtsp serves ONE RTSP client at a time (sequential accept loop), so the
    /// caller must stop the tab's LibVLC preview before <see cref="StartAsync"/>
    /// and restart it after <see cref="Stop"/> — otherwise this session just
    /// waits in the camera's accept backlog and DESCRIBE times out.
    ///
    /// The microphone starts recording immediately on Start; packets captured
    /// while the RTSP handshake is still running are queued and sent once PLAY
    /// succeeds, so the first words aren't cut off.
    /// </summary>
    public class TalkbackService : IDisposable
    {
        private const int SampleRate = 8000;
        private const int SamplesPerPacket = 160; // 20 ms
        private const byte InterleavedChannel = 4;
        private const string BackchannelRequire = "Require: www.onvif.org/ver20/backchannel\r\n";

        private readonly object _lock = new();
        private TcpClient? _tcp;
        private NetworkStream? _stream;
        private WaveInEvent? _waveIn;
        private readonly Queue<byte[]> _pending = new();
        private readonly List<byte> _sampleBuf = new();
        private bool _playing;
        private string _url = "";
        private string? _session;
        private int _cseq;
        private ushort _seq;
        private uint _timestamp;
        private readonly uint _ssrc = (uint)Random.Shared.Next();

        // RTSP Digest login (ak_rtsp's rtsp_user/rtsp_ha1). Empty user = none.
        private string _user = "", _password = "";
        private string? _realm, _nonce;

        public bool IsActive { get; private set; }

        /// <summary>Opens the mic and the backchannel session. Throws on
        /// failure (after cleaning up).</summary>
        public async Task StartAsync(string host, string user = "", string password = "", int rtspPort = 554)
        {
            if (IsActive) return;
            IsActive = true;
            _url = $"rtsp://{host}:{rtspPort}/";
            _user = user; _password = password; _realm = _nonce = null;
            _cseq = 0; _seq = 0; _timestamp = 0; _session = null; _playing = false;
            lock (_lock) { _pending.Clear(); _sampleBuf.Clear(); }

            try
            {
                _waveIn = new WaveInEvent
                {
                    WaveFormat = new WaveFormat(SampleRate, 16, 1),
                    BufferMilliseconds = 20,
                    NumberOfBuffers = 4,
                };
                _waveIn.DataAvailable += WaveIn_DataAvailable;
                _waveIn.StartRecording();

                await Task.Run(() => Handshake(host, rtspPort));

                lock (_lock)
                {
                    while (_pending.Count > 0) WriteRtp(_pending.Dequeue());
                    _playing = true;
                }

                var drain = new Thread(DrainLoop) { IsBackground = true };
                drain.Start();
            }
            catch
            {
                Stop();
                throw;
            }
        }

        /// <summary>Stops the mic, sends TEARDOWN and closes the session.
        /// Safe to call more than once.</summary>
        public void Stop()
        {
            if (!IsActive) return;
            IsActive = false;

            if (_waveIn != null)
            {
                _waveIn.DataAvailable -= WaveIn_DataAvailable;
                try { _waveIn.StopRecording(); } catch { }
                _waveIn.Dispose();
                _waveIn = null;
            }

            lock (_lock)
            {
                _playing = false;
                try
                {
                    if (_stream != null && _session != null)
                    {
                        var req = $"TEARDOWN {_url} RTSP/1.0\r\nCSeq: {++_cseq}\r\nSession: {_session}\r\n" +
                                  AuthHeader("TEARDOWN", _url) + "\r\n";
                        var b = Encoding.ASCII.GetBytes(req);
                        _stream.Write(b, 0, b.Length);
                    }
                }
                catch { }
                try { _stream?.Close(); _tcp?.Close(); } catch { }
                _stream = null;
                _tcp = null;
            }
        }

        private void Handshake(string host, int port)
        {
            _tcp = new TcpClient { NoDelay = true };
            var ar = _tcp.BeginConnect(host, port, null, null);
            if (!ar.AsyncWaitHandle.WaitOne(TimeSpan.FromSeconds(3)))
                throw new Exception("RTSP connect timed out");
            _tcp.EndConnect(ar);
            _stream = _tcp.GetStream();
            // The camera only answers once it accepts us, i.e. after any other
            // RTSP client (preview, NVR) has gone.
            _stream.ReadTimeout = 5000;

            var (_, sdp) = Request("DESCRIBE", _url, "Accept: application/sdp\r\n" + BackchannelRequire);
            if (!sdp.Contains("streamid=2"))
                throw new Exception("camera did not offer a backchannel (another RTSP client connected?)");

            var (head, _) = Request("SETUP", _url.TrimEnd('/') + "/streamid=2",
                $"Transport: RTP/AVP/TCP;unicast;interleaved={InterleavedChannel}-{InterleavedChannel + 1}\r\n" + BackchannelRequire);
            var m = Regex.Match(head, @"Session:\s*([^;\r\n]+)", RegexOptions.IgnoreCase);
            if (!m.Success) throw new Exception("SETUP reply has no Session");
            _session = m.Groups[1].Value.Trim();

            Request("PLAY", _url, $"Session: {_session}\r\nRange: npt=0.000-\r\n" + BackchannelRequire);
            _stream.ReadTimeout = Timeout.Infinite;
        }

        /// <summary>Digest Authorization header (RFC 2617, MD5, no qop: what
        /// ak_rtsp offers) once a 401 has given us realm + nonce, else "".</summary>
        private string AuthHeader(string method, string uri)
        {
            if (_nonce == null || _user.Length == 0) return "";
            static string Md5(string s) =>
                Convert.ToHexString(System.Security.Cryptography.MD5.HashData(Encoding.UTF8.GetBytes(s))).ToLowerInvariant();
            var response = Md5($"{Md5($"{_user}:{_realm}:{_password}")}:{_nonce}:{Md5($"{method}:{uri}")}");
            return $"Authorization: Digest username=\"{_user}\", realm=\"{_realm}\", nonce=\"{_nonce}\", " +
                   $"uri=\"{uri}\", response=\"{response}\"\r\n";
        }

        /// <summary>Sends one RTSP request and reads the reply (headers + body).
        /// A 401 with a Digest challenge is answered once with the login.
        /// Interleaved '$' frames can't arrive before PLAY, so a plain
        /// byte-wise header read is enough here.</summary>
        private (string head, string body) Request(string method, string uri, string extra, bool retried = false)
        {
            var req = $"{method} {uri} RTSP/1.0\r\nCSeq: {++_cseq}\r\n{AuthHeader(method, uri)}{extra}\r\n";
            var b = Encoding.ASCII.GetBytes(req);
            _stream!.Write(b, 0, b.Length);

            var (h, body) = ReadReply(method);
            var status = h.Split("\r\n")[0];
            if (status.Contains(" 401 "))
            {
                var ch = Regex.Match(h, @"WWW-Authenticate:\s*Digest\s+([^\r\n]*)", RegexOptions.IgnoreCase);
                if (_user.Length == 0)
                    throw new Exception($"{method}: the camera wants a stream user/password");
                if (!ch.Success || retried)
                    throw new Exception($"{method}: stream user/password not accepted");
                _realm = Regex.Match(ch.Groups[1].Value, "realm=\"([^\"]*)\"").Groups[1].Value;
                _nonce = Regex.Match(ch.Groups[1].Value, "nonce=\"([^\"]*)\"").Groups[1].Value;
                return Request(method, uri, extra, true);
            }
            if (!status.Contains(" 200 "))
                throw new Exception($"{method}: {status}");
            return (h, body);
        }

        private (string head, string body) ReadReply(string method)
        {
            var s = _stream!;
            var head = new StringBuilder();
            while (!head.ToString().EndsWith("\r\n\r\n"))
            {
                int c = s.ReadByte();
                if (c < 0) throw new Exception($"{method}: connection closed");
                head.Append((char)c);
            }
            var h = head.ToString();

            string body = "";
            var cl = Regex.Match(h, @"Content-Length:\s*(\d+)", RegexOptions.IgnoreCase);
            if (cl.Success)
            {
                var buf = new byte[int.Parse(cl.Groups[1].Value)];
                int got = 0;
                while (got < buf.Length)
                {
                    int n = s.Read(buf, got, buf.Length - got);
                    if (n <= 0) throw new Exception($"{method}: body truncated");
                    got += n;
                }
                body = Encoding.ASCII.GetString(buf);
            }
            return (h, body);
        }

        /// <summary>Reads and discards whatever the camera sends during the
        /// session (RTCP etc.) so its socket buffer never fills.</summary>
        private void DrainLoop()
        {
            var buf = new byte[4096];
            try
            {
                var s = _stream;
                while (IsActive && s != null && s.Read(buf, 0, buf.Length) > 0) { }
            }
            catch { }
        }

        private void WaveIn_DataAvailable(object? sender, WaveInEventArgs e)
        {
            lock (_lock)
            {
                for (int i = 0; i + 1 < e.BytesRecorded; i += 2)
                    _sampleBuf.Add(MuLawEncoder.LinearToMuLawSample(BitConverter.ToInt16(e.Buffer, i)));

                while (_sampleBuf.Count >= SamplesPerPacket)
                {
                    var payload = _sampleBuf.GetRange(0, SamplesPerPacket).ToArray();
                    _sampleBuf.RemoveRange(0, SamplesPerPacket);
                    if (_playing) WriteRtp(payload);
                    else _pending.Enqueue(payload);
                }
            }
        }

        /// <summary>Caller holds _lock.</summary>
        private void WriteRtp(byte[] payload)
        {
            if (_stream == null) return;
            var pkt = new byte[4 + 12 + payload.Length];
            int len = 12 + payload.Length;
            pkt[0] = (byte)'$';
            pkt[1] = InterleavedChannel;
            pkt[2] = (byte)(len >> 8);
            pkt[3] = (byte)len;
            pkt[4] = 0x80;                                   // V=2
            pkt[5] = (byte)(_seq == 0 ? 0x80 : 0x00);         // marker on first, PT 0 (PCMU)
            pkt[6] = (byte)(_seq >> 8);
            pkt[7] = (byte)_seq;
            pkt[8] = (byte)(_timestamp >> 24);
            pkt[9] = (byte)(_timestamp >> 16);
            pkt[10] = (byte)(_timestamp >> 8);
            pkt[11] = (byte)_timestamp;
            pkt[12] = (byte)(_ssrc >> 24);
            pkt[13] = (byte)(_ssrc >> 16);
            pkt[14] = (byte)(_ssrc >> 8);
            pkt[15] = (byte)_ssrc;
            Buffer.BlockCopy(payload, 0, pkt, 16, payload.Length);
            try
            {
                _stream.Write(pkt, 0, pkt.Length);
            }
            catch
            {
                _playing = false; // connection gone; Stop() cleans up
            }
            _seq++;
            _timestamp += (uint)payload.Length;
        }

        public void Dispose() => Stop();
    }
}
