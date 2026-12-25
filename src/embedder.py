"""CLAP audio embedding extractor with duration guard and reverb/delay-invariant core preprocessing."""

from __future__ import annotations

from pathlib import Path
import threading

import numpy as np
import torch
from transformers import ClapModel, ClapProcessor

from src.clap_audio import (  # noqa: F401  (re-exported: the rest of the code imports them from here)
    CLAP_SAMPLE_RATE,
    AudioTooLongError,
    InvalidAudioError,
    dereverberate_mid_core,
    get_audio_duration,
    load_and_preprocess_audio,
    preprocess_clap_waveform,
)


def _l2_normalize(vectors: np.ndarray) -> np.ndarray:
    arr = np.asarray(vectors, dtype=np.float32)
    norms = np.linalg.norm(arr, axis=-1, keepdims=True)
    norms = np.maximum(norms, 1e-12)
    return (arr / norms).astype(np.float32)


class ClapEmbedder:
    """Extracts L2-normalized CLAP audio embeddings using HuggingFace transformers."""

    def __init__(self, model_name: str = "laion/clap-htsat-unfused", device: str | None = None) -> None:
        self.model_name = model_name
        self.device = device or ("cuda" if torch.cuda.is_available() else "cpu")
        self._lock = threading.Lock()
        self._processor: ClapProcessor | None = None
        self._model: ClapModel | None = None

    @property
    def is_loaded(self) -> bool:
        return self._model is not None and self._processor is not None

    def load(self) -> None:
        """Lazy-load CLAP model and processor into memory (offline-first from local cache)."""
        if self.is_loaded:
            return
        with self._lock:
            if self.is_loaded:
                return
            try:
                processor = ClapProcessor.from_pretrained(self.model_name, local_files_only=True)
                model = ClapModel.from_pretrained(self.model_name, local_files_only=True).to(self.device)
            except Exception:
                processor = ClapProcessor.from_pretrained(self.model_name)
                model = ClapModel.from_pretrained(self.model_name).to(self.device)
            model.eval()
            self._processor = processor
            self._model = model

    def _extract_audio_tensor(self, outputs: object) -> torch.Tensor:
        if isinstance(outputs, torch.Tensor):
            return outputs
        if hasattr(outputs, "pooler_output") and outputs.pooler_output is not None:
            return outputs.pooler_output
        if hasattr(outputs, "audio_embeds") and outputs.audio_embeds is not None:
            return outputs.audio_embeds
        if hasattr(outputs, "last_hidden_state") and outputs.last_hidden_state is not None:
            return outputs.last_hidden_state.mean(dim=1)
        raise TypeError(f"Unexpected CLAP output type: {type(outputs)}")

    def embed_waveforms(self, waveforms: list[np.ndarray]) -> np.ndarray:
        """Compute L2-normalized embeddings for a batch of 48 kHz mono waveforms."""
        self.load()
        assert self._processor is not None and self._model is not None

        # Call the feature extractor directly: ClapProcessor names the audio argument `audios` in
        # transformers 4.x (still used on Intel Macs, see requirements.txt) and `audio` in 5.x.
        # Default padding ("repeatpad") matches what the 5.x processor produced with padding=True.
        inputs = self._processor.feature_extractor(
            waveforms,
            sampling_rate=CLAP_SAMPLE_RATE,
            return_tensors="pt",
        )
        inputs = {k: v.to(self.device) for k, v in inputs.items()}

        with torch.no_grad():
            raw_out = self._model.get_audio_features(**inputs)
            tensor_out = self._extract_audio_tensor(raw_out)
            vecs = tensor_out.detach().cpu().numpy().astype(np.float32)

        return _l2_normalize(vecs)

    def embed_waveform(
        self,
        waveform: np.ndarray,
        sr: int = CLAP_SAMPLE_RATE,
        apply_dereverb: bool = True,
    ) -> np.ndarray:
        """Compute L2-normalized 1D CLAP embedding for an in-memory waveform."""
        processed = preprocess_clap_waveform(
            waveform,
            sr=sr,
            target_sr=CLAP_SAMPLE_RATE,
            apply_dereverb=apply_dereverb,
        )
        return self.embed_waveforms([processed])[0]

    def embed_file(
        self,
        audio_path: Path,
        enforce_max_duration: float | None = None,
        apply_dereverb: bool = True,
        offset_sec: float = 0.0,
        duration_sec: float | None = None,
    ) -> np.ndarray:
        """Compute L2-normalized 1D CLAP embedding for a single audio file."""
        waveform = load_and_preprocess_audio(
            audio_path,
            enforce_max_duration=enforce_max_duration,
            apply_dereverb=apply_dereverb,
            offset_sec=offset_sec,
            duration_sec=duration_sec,
        )
        return self.embed_waveforms([waveform])[0]

    def embed_batch(
        self,
        audio_paths: list[Path],
        batch_size: int = 16,
        apply_dereverb: bool = True,
    ) -> np.ndarray:
        """Compute L2-normalized 2D CLAP embeddings (N, D) for a list of audio files."""
        if not audio_paths:
            return np.zeros((0, 512), dtype=np.float32)

        chunks: list[np.ndarray] = []
        for start in range(0, len(audio_paths), batch_size):
            batch_paths = audio_paths[start : start + batch_size]
            waveforms = [load_and_preprocess_audio(p, apply_dereverb=apply_dereverb) for p in batch_paths]
            chunks.append(self.embed_waveforms(waveforms))
        return np.vstack(chunks).astype(np.float32)
