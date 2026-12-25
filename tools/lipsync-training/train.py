"""Trains lipsync-net: 16 kHz speech in, the weights of 15 mouth shapes every 20 ms out, in any language.

    python3 tools/lipsync-training/train.py --data <folder of align.py's and speak.py's output> --out <folder>
    python3 tools/lipsync-training/train.py --check      # the targets' and the net's own checks

Writes <out>/lipsync.pt and <out>/lipsync.onnx. The net pads nothing: CONTEXT samples give the first
shape and each STEP more another one, so an engine that keeps the last CONTEXT - STEP samples gets the
same shapes for any chunk size. The mel spectrum is in the file: there are no features to compute outside.

Needs: pip install torch==2.16.0 onnx onnxscript onnxruntime==1.32.0 numpy. Repeating a run gives a
model as good, not the same bytes: Apple's GPU doesn't add in a fixed order.
"""

import argparse
import json
import math
import sys
import time
import wave
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import numpy as np
import torch
from torch import nn

sys.path.insert(0, str(Path(__file__).resolve().parent))
import visemes  # noqa: E402

RATE, STEP = 16000, 320            # a shape every 20 ms
LOOK_AHEAD = 0.080                 # what the engine reports as its latency
FFT, HOP, WINDOW, MELS = 512, 160, 400, 40
GRID = 0.010                       # of the targets
SEED = 2026
SHAPES = len(visemes.VISEMES)
CLOSURES = [visemes.VISEMES.index(name) for name in visemes.CLOSURES]


# ---- What the mouth should do ----

def smooth(track, seconds):
    width = max(1, round(seconds / GRID)) | 1
    kernel = np.hanning(width + 2)[1:-1]
    padded = np.pad(track, ((width // 2, width // 2), (0, 0)), mode="edge")
    return np.stack([np.convolve(padded[:, column], kernel / kernel.sum(), "valid") for column in range(track.shape[1])], axis=1)


def targets(phones, seconds):
    """([times, 15] weights that sum to 1, [times] known): neighbours overlap, as mouths do, but
    closed lips and lip on teeth are complete in the middle of their sound, however short."""
    count = math.ceil(seconds / GRID)
    track, known = np.zeros((count, SHAPES), np.float32), np.ones(count, np.float32)
    track[:, 0] = 1
    closed = np.zeros((count, SHAPES), np.float32)
    for start, end, shape in visemes.timeline(phones):
        first, last = round(start / GRID), max(round(end / GRID), round(start / GRID) + 1)
        if shape is None:
            known[first:last] = 0
            continue
        track[first:last] = 0
        for name, weight in shape.items():
            track[first:last, visemes.VISEMES.index(name)] = weight
        name = visemes.main_shape(shape)
        if name in visemes.CLOSURES and shape[name] == 1:
            middle, half = (first + last - 1) / 2, max((last - first) / 2 - 1, 1)
            away = np.abs(np.arange(count) - middle) - half
            closed[:, visemes.VISEMES.index(name)] = np.maximum(closed[:, visemes.VISEMES.index(name)], np.clip(1 - away / 3, 0, 1))
    others = smooth(track, 0.07)
    others[:, CLOSURES] = np.where(closed.sum(1, keepdims=True) > 0, 0, others[:, CLOSURES])
    others /= np.maximum(others.sum(1, keepdims=True), 1e-6)
    closed /= np.maximum(closed.sum(1, keepdims=True), 1)
    return (closed + others * (1 - closed.sum(1, keepdims=True))).astype(np.float32), known


# ---- The net ----

class Block(nn.Module):
    """A depthwise-separable convolution over time, its input added back; unpadded."""

    def __init__(self, channels, dilation):
        super().__init__()
        self.trim = 2 * dilation
        self.layers = nn.Sequential(nn.Conv1d(channels, channels, 5, dilation=dilation, groups=channels, bias=False), nn.BatchNorm1d(channels),
                                    nn.Conv1d(channels, channels, 1, bias=False), nn.BatchNorm1d(channels), nn.ReLU())

    def forward(self, x):
        return x[:, :, self.trim:-self.trim] + self.layers(x)


class LipSyncNet(nn.Module):
    def __init__(self, channels=96):
        super().__init__()
        self.register_buffer("window", nn.functional.pad(torch.hann_window(WINDOW), ((FFT - WINDOW) // 2,) * 2))
        self.register_buffer("mel", mel_filters())
        self.net = nn.Sequential(
            nn.BatchNorm1d(MELS), nn.Conv1d(MELS, channels, 3, bias=False), nn.BatchNorm1d(channels), nn.ReLU(), Block(channels, 1),
            nn.Conv1d(channels, channels, 2, stride=2, groups=channels, bias=False), nn.BatchNorm1d(channels),
            Block(channels, 1), Block(channels, 2), Block(channels, 4), Block(channels, 1), nn.Conv1d(channels, SHAPES, 1))

    def forward(self, audio):
        """[batch, samples] to [batch, shapes in time, 15] before the softmax."""
        spectrum = torch.stft(audio, FFT, HOP, FFT, self.window, center=False, return_complex=True)
        power = spectrum.real ** 2 + spectrum.imag ** 2
        return self.net(torch.log(self.mel @ power + 1e-6)).transpose(1, 2)


FRAMES = 2 * (1 + 4 * (1 + 2 + 4 + 1)) + 4 + 2   # of the spectrum, for one shape
CONTEXT = (FRAMES - 1) * HOP + FFT


def mel_filters():
    def mel(hertz):
        return 2595 * np.log10(1 + hertz / 700)
    edges = 700 * (10 ** (np.linspace(mel(60), mel(7600), MELS + 2) / 2595) - 1)
    bins = np.arange(FFT // 2 + 1) * RATE / FFT
    left, centre, right = edges[:-2, None], edges[1:-1, None], edges[2:, None]
    return torch.tensor(np.maximum(0, np.minimum((bins - left) / (centre - left), (right - bins) / (right - centre))), dtype=torch.float32)


class Weights(nn.Module):   # what is exported
    def __init__(self, net):
        super().__init__()
        self.net = net

    def forward(self, audio):
        return torch.softmax(self.net(audio), dim=2)


# ---- Speech ----

class Speech:
    """Every clip of some folders in memory."""

    def __init__(self, folders):
        self.audio, self.targets, self.known, self.groups = [], [], [], []
        for folder in folders:
            rows = [json.loads(line) for line in (folder / "aligned.jsonl").read_text(encoding="utf-8").splitlines()]
            with ThreadPoolExecutor(4) as pool:
                clips = list(pool.map(lambda row: self.read(folder, row), rows))
            self.groups.append(range(len(self.audio), len(self.audio) + len(clips)))
            for audio, target, known in clips:
                self.audio.append(audio)
                self.targets.append(target)
                self.known.append(known)

    @staticmethod
    def read(folder, row):
        with wave.open(str(folder / "wav" / f"{row['id']}.wav"), "rb") as file:
            audio = np.frombuffer(file.readframes(file.getnframes()), dtype="<i2")
        return audio, *targets(row["phones"], len(audio) / RATE)


def example(speech, chance, steps):
    """A piece of a clip as another speaker, microphone and level might give it, and its targets."""
    group = speech.groups[chance.integers(len(speech.groups))]
    index = group[chance.integers(len(group))]
    audio, target, known = speech.audio[index], speech.targets[index], speech.known[index]
    length = CONTEXT + (steps - 1) * STEP
    pace = chance.uniform(0.85, 1.18)   # speed and pitch together
    taken = round(length * pace)
    start = int(chance.integers(-CONTEXT // 2, max(len(audio) - taken // 2, 1)))
    piece = np.zeros(taken, np.float32)
    first, last = max(start, 0), min(start + taken, len(audio))
    piece[first - start: last - start] = audio[first:last] / 32768.0
    piece *= 0.5 / max(np.abs(piece).max(), 0.02)

    spectrum = np.fft.rfft(piece)
    hertz = np.arange(len(spectrum)) * RATE / taken * pace   # as they will sound
    gains = np.interp(np.log2(hertz + 50), np.log2([50, 200, 600, 1500, 3500, 8100]), chance.uniform(-6, 6, 6))
    spectrum *= 10 ** (gains / 20)
    if chance.random() < 0.2:                               # a telephone, a low-rate voice
        cut = chance.uniform(3400, 5500)
        spectrum *= 1 / (1 + (hertz / cut) ** 16)
    resampled = np.zeros(length // 2 + 1, np.complex128)
    shared = min(len(resampled), len(spectrum))
    resampled[:shared] = spectrum[:shared]
    piece = np.fft.irfft(resampled, length) * (length / taken)
    piece = piece * 10 ** (chance.uniform(-24, 6) / 20) + chance.normal(0, 10 ** chance.uniform(-5, -3), length)
    piece = np.clip(piece, -1, 1)

    ends = CONTEXT + np.arange(steps) * STEP
    times = (start + (ends - STEP / 2 - LOOK_AHEAD * RATE) * pace) / RATE
    places = np.round(times / GRID - 0.5).astype(int)
    outside = (places < 0) | (places >= len(target))
    wanted = target[np.clip(places, 0, len(target) - 1)]
    wanted[outside] = np.eye(SHAPES, dtype=np.float32)[0]
    sure = np.where(outside, 1, known[np.clip(places, 0, len(target) - 1)])
    return piece.astype(np.float32), wanted, sure.astype(np.float32)


def score(net, speech, device):
    """Per folder: the shapes' mean F1 by time, closures shown, and shown closures that were there."""
    results = []
    for group in speech.groups:
        right, said, shown = np.zeros(SHAPES), np.zeros(SHAPES), np.zeros(SHAPES)
        caught = closures = true_alarms = alarms = 0
        for index in group:
            audio = speech.audio[index] / 32768.0
            padded = np.concatenate([np.zeros(CONTEXT - STEP), audio * 0.7 / max(np.abs(audio).max(), 1e-3), np.zeros(RATE // 5)]).astype(np.float32)
            with torch.no_grad():
                strongest = net(torch.from_numpy(padded)[None].to(device))[0].argmax(1).cpu().numpy()
            at = np.floor(((np.arange(len(speech.targets[index])) + 0.5) * GRID + LOOK_AHEAD) / (STEP / RATE)).astype(int)
            guess = strongest[np.minimum(at, len(strongest) - 1)]
            truth = np.where(speech.known[index] > 0, speech.targets[index].argmax(1), -1)
            for shape in range(SHAPES):
                right[shape] += np.sum((guess == shape) & (truth == shape))
                said[shape] += np.sum(truth == shape)
                shown[shape] += np.sum((guess == shape) & (truth >= 0))
            for shape in CLOSURES:
                for one, other, counts in ((truth, guess, "said"), (guess, truth, "shown")):
                    edges = np.flatnonzero(np.diff(np.concatenate([[0], one == shape, [0]]).astype(int)))
                    hits = [np.any(other[max(a - 3, 0): b + 3] == shape) for a, b in zip(edges[::2], edges[1::2])]
                    if counts == "said":
                        closures, caught = closures + len(hits), caught + sum(hits)
                    else:
                        alarms, true_alarms = alarms + len(hits), true_alarms + sum(hits)
        present = said > 0
        results.append((np.mean(2 * right[present] / (said + shown)[present]), caught / max(closures, 1), true_alarms / max(alarms, 1)))
    return results


def train(arguments):
    torch.manual_seed(SEED)
    device = "mps" if torch.backends.mps.is_available() else "cuda" if torch.cuda.is_available() else "cpu"
    folders = sorted(path.parent for path in arguments.data.glob("*/train/aligned.jsonl"))
    held_out = sorted(path.parent for path in arguments.data.glob("*/dev/aligned.jsonl"))
    speech, unheard = Speech(folders), Speech(held_out)
    for folder, group in zip(folders, speech.groups):
        print(f"{folder}: {len(group)} clips, {sum(len(speech.audio[i]) for i in group) / RATE / 3600:.1f} h", flush=True)
    share = sum(target.sum(0) for target in speech.targets)
    share = share / share.sum()
    importance = np.clip(np.sqrt(1 / SHAPES / np.maximum(share, 1e-6)), 0.5, 3)   # rare shapes count more, closures among them
    print("share and importance:", " ".join(f"{name} {part:.3f}x{weight:.1f}" for name, part, weight in zip(visemes.VISEMES, share, importance)), flush=True)
    importance = torch.tensor(importance, dtype=torch.float32, device=device)

    net = LipSyncNet().to(device)
    print(f"{sum(parameter.numel() for parameter in net.parameters())} weights, {CONTEXT / RATE * 1000:.0f} ms of context, on {device}", flush=True)
    optimizer = torch.optim.AdamW(net.parameters(), lr=3e-3, weight_decay=1e-2)
    schedule = torch.optim.lr_scheduler.OneCycleLR(optimizer, 3e-3, total_steps=arguments.steps, pct_start=0.1)

    def batch(number):
        chance = np.random.default_rng([SEED, number])
        audio, wanted, sure = zip(*(example(speech, chance, 100) for _ in range(arguments.batch)))
        return torch.from_numpy(np.stack(audio)), torch.from_numpy(np.stack(wanted)), torch.from_numpy(np.stack(sure))

    started, losses = time.time(), []
    with ThreadPoolExecutor(6) as pool:
        waiting = [pool.submit(batch, number) for number in range(min(12, arguments.steps))]
        for step in range(arguments.steps):
            audio, wanted, sure = (tensor.to(device) for tensor in waiting.pop(0).result())
            if step + 12 < arguments.steps:
                waiting.append(pool.submit(batch, step + 12))
            logs = torch.log_softmax(net(audio), dim=2)
            loss = -((wanted * importance * logs).sum(2) * sure).sum() / sure.sum()
            optimizer.zero_grad()
            loss.backward()
            optimizer.step()
            schedule.step()
            if step % 50 == 0:
                losses.append(loss.item())
            if (step + 1) % arguments.every == 0 or step + 1 == arguments.steps:
                net.eval()
                line = "  ".join(f"{folder.parent.name} {f1:.3f}/{recall:.2f}/{precision:.2f}"
                                 for folder, (f1, recall, precision) in zip(held_out, score(net, unheard, device)))
                net.train()
                print(f"{step + 1} steps, {time.time() - started:.0f} s, loss {np.mean(losses[-20:]):.3f}  F1/closures/precision: {line}", flush=True)
    arguments.out.mkdir(parents=True, exist_ok=True)
    net = net.cpu().eval()
    torch.save(net.state_dict(), arguments.out / "lipsync.pt")
    export(net, arguments.out / "lipsync.onnx")


def export(net, path):
    import onnx
    import onnxruntime
    audio = torch.randn(1, CONTEXT + 9 * STEP) * 0.1
    torch.onnx.export(Weights(net).eval(), (audio,), str(path), input_names=["audio"], output_names=["weights"], dynamo=True, external_data=False,
                      dynamic_shapes=({1: torch.export.Dim("samples", min=CONTEXT)},), opset_version=18)
    model = onnx.load(path)
    for part in (model.graph, *model.graph.node, *model.graph.value_info):   # the exporter's stack traces: this machine's paths
        part.doc_string = ""
        del part.metadata_props[:]
    for key, value in {"look_ahead_ms": round(LOOK_AHEAD * 1000), "step_samples": STEP, "context_samples": CONTEXT, "shapes": ",".join(visemes.VISEMES)}.items():
        entry = model.metadata_props.add()
        entry.key, entry.value = key, str(value)
    onnx.save(model, path)
    assert str(Path(__file__).resolve().parent).encode() not in path.read_bytes(), "the model names this machine's folders"
    session = onnxruntime.InferenceSession(str(path), providers=["CPUExecutionProvider"])
    for count in (1, 5, 40):
        audio = torch.randn(1, CONTEXT + (count - 1) * STEP) * 0.1
        with torch.no_grad():
            expected = Weights(net)(audio).numpy()
        given = session.run(None, {"audio": audio.numpy()})[0]
        assert given.shape == (1, count, SHAPES) and np.abs(given - expected).max() < 1e-4, (given.shape, np.abs(given - expected).max())
    print(f"{path}: {path.stat().st_size / 1024:.0f} KB, the same as in torch", flush=True)


def check():
    # "ama": closed lips are complete even in 20 ms, and the vowels show around them
    wanted, known = targets([[0, 0.1, "sil"], [0.1, 0.3, "a"], [0.3, 0.32, "m"], [0.32, 0.5, "a"], [0.5, 0.6, "spn"]], 0.6)
    assert np.allclose(wanted.sum(1), 1, atol=1e-5) and wanted[30:32, visemes.VISEMES.index("PP")].min() == 1, wanted[28:35]
    assert wanted[20].argmax() == visemes.VISEMES.index("AA") and known[:50].all() and not known[50:].any()
    net = LipSyncNet().eval()
    assert net(torch.zeros(2, CONTEXT)).shape == (2, 1, SHAPES) and net(torch.zeros(1, CONTEXT + 7 * STEP)).shape == (1, 8, SHAPES)
    print("train: all passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--data", type=Path)
    parser.add_argument("--out", type=Path)
    parser.add_argument("--steps", type=int, default=16000)
    parser.add_argument("--batch", type=int, default=64)
    parser.add_argument("--every", type=int, default=2000, help="score the held-out voices this often")
    parser.add_argument("--check", action="store_true")
    chosen = parser.parse_args()
    if chosen.check:
        check()
    elif chosen.data and chosen.out:
        train(chosen)
    else:
        parser.error("--data and --out, or --check")
