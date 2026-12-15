// Video stream quality presets. The client subscribes to the server's stream
// with {"t":"stream","on":1,"mode":"webrtc"|"jpeg","w":...,"fps":...,"q":...,"bitrate":...}
// and unsubscribes with {"t":"stream","on":0}.

export type VideoQuality = 'low' | 'med' | 'high';

export interface StreamParams {
  w: number;
  fps: number;
  q: number;
  bitrate: number;
}

export const VIDEO_PRESETS: Record<VideoQuality, StreamParams> = {
  low:  { w: 960,  fps: 60, q: 55, bitrate: 6_000_000 },
  med:  { w: 1280, fps: 60, q: 70, bitrate: 12_000_000 },
  high: { w: 1920, fps: 60, q: 80, bitrate: 20_000_000 },
};
