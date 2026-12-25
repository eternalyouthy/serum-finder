"""CLAP input preprocessing (decode, trim, normalise) without torch.

Render workers need only this part of the CLAP code. It lives apart from src.embedder because that
module imports torch and transformers: about 10 s and 0.8 GB for every worker, and a new worker
starts every few presets. Never import torch or transformers here (test_worker_does_not_load_torch).
"""

from __future__ import annotations

from pathlib import Path

import librosa
import numpy as np
import soundfile as sf

CLAP_SAMPLE_RATE = 48000


class AudioTooLongError(ValueError):
    """Raised when an input sample exceeds the maximum allowed query duration."""


class InvalidAudioError(ValueError):
    """Raised when an input audio file is empty, corrupted, or cannot be decoded."""


def get_audio_duration(audio_path: Path) -> float:
    """Return audio duration in seconds without decoding the full waveform when possible."""
    try:
        if audio_path.stat().st_size == 0:
            raise InvalidAudioError("Audio file is empty (0 bytes).")
    except OSError as exc:
        raise InvalidAudioError(f"Cannot read audio file: {exc}") from exc

    try:
        info = sf.info(str(audio_path))
        if info.samplerate > 0:
            return float(info.frames) / float(info.samplerate)
    except Exception:
        pass
    try:
        dur = float(librosa.get_duration(path=str(audio_path)))
    except Exception as exc:
        raise InvalidAudioError(f"Unreadable or unsupported audio file: {exc}") from exc
    if not np.isfinite(dur) or dur < 0.0:
        raise InvalidAudioError("Audio file has an invalid duration.")
    return dur


def dereverberate_mid_core(
    audio: np.ndarray,
    sr: int = CLAP_SAMPLE_RATE,
    max_core_sec: float = 2.0,
) -> np.ndarray:
    """Extract Mid-channel onset-aligned timbre core and suppress late reverb/delay tails."""
    arr = np.asarray(audio, dtype=np.float32)
    if arr.ndim == 2:
        # Mid signal attenuates decorrelated stereo reverb and ping-pong delay
        mono = 0.5 * (arr[0] + arr[1]) if arr.shape[0] <= 2 else np.mean(arr, axis=0)
    else:
        mono = arr

    if mono.size == 0:
        return np.zeros(sr, dtype=np.float32)

    trimmed, _ = librosa.effects.trim(mono, top_db=35)
    if trimmed.size >= int(0.1 * sr):
        mono = trimmed

    max_samples = int(max_core_sec * sr)
    if mono.size > max_samples:
        # Focus around the strongest onset / transient core rather than long reverb/delay tails
        hop = 512
        onset_env = librosa.onset.onset_strength(y=mono, sr=sr, hop_length=hop)
        if onset_env.size > 0:
            peak_frame = int(np.argmax(onset_env))
            start_sample = max(0, peak_frame * hop - int(0.05 * sr))
            end_sample = start_sample + max_samples
            if end_sample > mono.size:
                end_sample = mono.size
                start_sample = max(0, end_sample - max_samples)
            mono = mono[start_sample:end_sample]
        else:
            mono = mono[:max_samples]

    # Gentle spectral late-reverb suppression (delayed exponentially smoothed envelope subtraction)
    if mono.size >= 2048:
        n_fft = 1024
        hop_len = 256
        stft = librosa.stft(mono, n_fft=n_fft, hop_length=hop_len)
        mag = np.abs(stft)
        phase = stft / np.maximum(mag, 1e-8)

        delay_frames = 8  # ~42ms early reflection threshold
        decay = 0.82
        alpha = 0.45
        floor_ratio = 0.25

        n_bins, n_frames = mag.shape
        if n_frames > delay_frames + 2:
            smoothed = np.zeros_like(mag)
            acc = np.zeros(n_bins, dtype=np.float32)
            for t in range(delay_frames, n_frames):
                acc = decay * acc + (1.0 - decay) * mag[:, t - delay_frames]
                smoothed[:, t] = acc
            clean_mag = np.maximum(mag - alpha * smoothed, floor_ratio * mag)
            reconstructed = librosa.istft(clean_mag * phase, hop_length=hop_len, length=mono.size)
            if reconstructed.size == mono.size and np.max(np.abs(reconstructed)) > 1e-6:
                mono = reconstructed.astype(np.float32)

    peak = float(np.max(np.abs(mono)))
    if peak > 1e-6:
        mono = mono / peak
    return mono.astype(np.float32)


def preprocess_clap_waveform(
    audio: np.ndarray,
    sr: int = CLAP_SAMPLE_RATE,
    target_sr: int = CLAP_SAMPLE_RATE,
    trim_top_db: float = 35.0,
    max_duration_sec: float = 10.0,
    apply_dereverb: bool = True,
) -> np.ndarray:
    """Resample an in-memory waveform to target_sr and apply CLAP preprocessing."""
    y = np.asarray(audio, dtype=np.float32)
    if y.size > 0 and not np.isfinite(y).all():
        raise InvalidAudioError("Audio file contains NaN or Inf samples.")

    if y.size == 0:
        return np.zeros(target_sr, dtype=np.float32)

    if sr != target_sr:
        y = librosa.resample(y, orig_sr=sr, target_sr=target_sr).astype(np.float32)

    if apply_dereverb:
        return dereverberate_mid_core(y, sr=target_sr, max_core_sec=min(2.0, max_duration_sec))

    if y.ndim == 2:
        y = np.mean(y, axis=0).astype(np.float32)

    trimmed, _ = librosa.effects.trim(y, top_db=trim_top_db)
    if trimmed.size >= int(0.1 * target_sr):
        y = trimmed

    max_samples = int(max_duration_sec * target_sr)
    if y.size > max_samples:
        y = y[:max_samples]

    peak = float(np.max(np.abs(y)))
    if peak > 1e-6:
        y = y / peak
    return y.astype(np.float32)


def load_and_preprocess_audio(
    audio_path: Path,
    target_sr: int = CLAP_SAMPLE_RATE,
    trim_top_db: float = 35.0,
    max_duration_sec: float = 10.0,
    enforce_max_duration: float | None = None,
    apply_dereverb: bool = True,
    offset_sec: float = 0.0,
    duration_sec: float | None = None,
) -> np.ndarray:
    """Load audio at 48 kHz, optionally enforce max duration, and extract dry timbre core."""
    if enforce_max_duration is not None:
        dur = get_audio_duration(audio_path)
        if dur > enforce_max_duration:
            raise AudioTooLongError(
                f"Sample duration ({dur:.1f}s) exceeds the {enforce_max_duration:.0f}s limit. "
                f"Please trim the sample to <= {enforce_max_duration:.0f}s to avoid bugs."
            )

    try:
        y, _ = librosa.load(
            str(audio_path),
            sr=target_sr,
            mono=not apply_dereverb,
            offset=max(0.0, float(offset_sec)),
            duration=duration_sec,
        )
    except Exception as exc:
        raise InvalidAudioError(f"Failed to decode audio file: {exc}") from exc
    return preprocess_clap_waveform(
        y,
        sr=target_sr,
        target_sr=target_sr,
        trim_top_db=trim_top_db,
        max_duration_sec=max_duration_sec,
        apply_dereverb=apply_dereverb,
    )
