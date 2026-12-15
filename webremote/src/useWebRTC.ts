import { useEffect, useRef, useState } from 'react';

export function useWebRTC(
  send: (msg: unknown) => void,
  enabled: boolean,
  onFallback?: (reason: string) => void
) {
  const pcRef = useRef<RTCPeerConnection | null>(null);
  // Remote ICE candidates that arrive before setRemoteDescription resolves.
  // addIceCandidate throws in that state, so they wait here and flush after.
  const pendingCandidatesRef = useRef<RTCIceCandidateInit[]>([]);
  const remoteDescSetRef = useRef(false);
  const onFallbackRef = useRef(onFallback);
  onFallbackRef.current = onFallback;
  const [stream, setStream] = useState<MediaStream | null>(null);
  const [rtcFps, setRtcFps] = useState<number | null>(null);
  const [rttMs, setRttMs] = useState<number | null>(null);

  useEffect(() => {
    if (!enabled) {
      if (pcRef.current) {
        pcRef.current.close();
        pcRef.current = null;
      }
      pendingCandidatesRef.current = [];
      remoteDescSetRef.current = false;
      setStream(null);
      setRtcFps(null);
      setRttMs(null);
      return;
    }

    // LAN-only remote: host candidates suffice; no external STUN servers.
    const pc = new RTCPeerConnection({ iceServers: [] });
    pcRef.current = pc;
    pendingCandidatesRef.current = [];
    remoteDescSetRef.current = false;
    let decodedAnyFrame = false;
    let fallbackFired = false;
    let prevFrames = 0;
    let prevStatTime = 0;

    const triggerFallback = (reason: string) => {
      if (fallbackFired) return;
      fallbackFired = true;
      console.warn('[webrtc] falling back to JPEG:', reason);
      onFallbackRef.current?.(reason);
    };

    pc.addTransceiver('video', { direction: 'recvonly' });

    pc.oniceconnectionstatechange = () => {
      console.log('[webrtc] ice:', pc.iceConnectionState);
      if (pc.iceConnectionState === 'failed') triggerFallback('ice_failed');
    };
    pc.onconnectionstatechange = () => {
      console.log('[webrtc] pc:', pc.connectionState);
      if (pc.connectionState === 'failed') triggerFallback('pc_failed');
    };

    const watchdog = setTimeout(() => {
      if (!decodedAnyFrame) triggerFallback('timeout');
    }, 5000);

    const statsTimer = setInterval(async () => {
      if (pc.connectionState !== 'connected') return;
      try {
        const stats = await pc.getStats();
        stats.forEach(r => {
          if (r.type === 'inbound-rtp' && r.kind === 'video') {
            const frames = Number(r.framesDecoded ?? 0);
            if (frames > 0) decodedAnyFrame = true;
            if (typeof r.framesPerSecond === 'number' && r.framesPerSecond >= 0) {
              setRtcFps(Math.round(r.framesPerSecond));
            } else if (prevStatTime > 0 && r.timestamp > prevStatTime) {
              const dtSec = (r.timestamp - prevStatTime) / 1000;
              setRtcFps(Math.round((frames - prevFrames) / dtSec));
            }
            prevFrames = frames;
            prevStatTime = r.timestamp;
          } else if (r.type === 'candidate-pair' && r.state === 'succeeded' && typeof r.currentRoundTripTime === 'number') {
            setRttMs(Math.round(r.currentRoundTripTime * 1000));
          }
        });
      } catch { /* ignore closed pc */ }
    }, 1000);

    pc.ontrack = (e) => {
      if (e.streams && e.streams[0]) {
        setStream(e.streams[0]);
      } else {
        const ms = new MediaStream();
        ms.addTrack(e.track);
        setStream(ms);
      }
    };

    pc.onicecandidate = (e) => {
      if (e.candidate) {
        send({
          t: 'webrtc_ice',
          candidate: e.candidate.candidate,
          sdpMid: e.candidate.sdpMid,
          sdpMLineIndex: e.candidate.sdpMLineIndex
        });
      }
    };

    pc.onnegotiationneeded = async () => {
      try {
        const offer = await pc.createOffer();
        await pc.setLocalDescription(offer);
        send({ t: 'webrtc_offer', type: 'offer', sdp: offer.sdp });
      } catch (e) {
        console.warn('WebRTC offer failed:', e);
      }
    };

    return () => {
      clearTimeout(watchdog);
      clearInterval(statsTimer);
      pc.close();
      pcRef.current = null;
      pendingCandidatesRef.current = [];
      remoteDescSetRef.current = false;
      setStream(null);
      setRtcFps(null);
      setRttMs(null);
    };
  }, [enabled, send]);

  const addCandidate = (pc: RTCPeerConnection, init: RTCIceCandidateInit) => {
    pc.addIceCandidate(new RTCIceCandidate(init))
      .catch(e => console.warn('WebRTC addIceCandidate failed:', e));
  };

  const handleMessage = (msg: any) => {
    if (msg.t === 'webrtc_error') {
      console.warn('[webrtc] server error:', msg.reason);
      onFallbackRef.current?.(String(msg.reason ?? 'server_error'));
      return;
    }
    const pc = pcRef.current;
    if (!pc) return;
    if (msg.t === 'webrtc_answer' && msg.sdp) {
      pc.setRemoteDescription(new RTCSessionDescription({ type: 'answer', sdp: msg.sdp }))
        .then(() => {
          remoteDescSetRef.current = true;
          for (const c of pendingCandidatesRef.current) addCandidate(pc, c);
          pendingCandidatesRef.current = [];
        })
        .catch(e => console.warn('WebRTC setRemoteDescription failed:', e));
    } else if ((msg.t === 'webrtc_ice' || msg.t === 'webrtc_candidate') && msg.candidate) {
      // Server (libdatachannel) sends sdpMid but no sdpMLineIndex — default
      // the mid so the browser can match the m-line.
      const init: RTCIceCandidateInit = {
        candidate: msg.candidate,
        sdpMid: msg.sdpMid ?? 'video',
        sdpMLineIndex: msg.sdpMLineIndex ?? 0
      };
      if (remoteDescSetRef.current) {
        addCandidate(pc, init);
      } else {
        pendingCandidatesRef.current.push(init);
      }
    }
  };

  return { stream, handleMessage, rtcFps, rttMs };
}
