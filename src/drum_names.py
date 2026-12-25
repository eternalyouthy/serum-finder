"""Is a preset a drum sound (kick, snare, hat, percussion, ...)? By its names only, like "Hide arps":
the folders it lies in and its own name.

A wrong "yes" hides a preset the user looks for, a wrong "no" only leaves one drum in the list, so
every doubtful case is a "no". What the words alone get wrong (rules and checks from Synth Finder, 75,000 presets):

- "Percussive ..." folders hold kalimbas, mallets and hang drums, "Bass Percussive" basses.
- "Drum & Bass" (also "Drum_&_Bass") is a genre; log, steel, hang and tongue drums play melodies.
- "Kick Bass", "Perc Pluck", "Hammond Percussion" are played as notes; "Bass Drum" is a drum.
- "Tom" is also a person, a cowbell is a lead in phonk, a crash is mostly a car or a transition: none of
  them counts without another drum word.
- Prefixes such as CH, SD, DS, CP, PR are chords, authors and packs. Only "DR" is a drum.
"""

from __future__ import annotations

import re
from functools import lru_cache
from typing import Sequence

_B, _E = r"(?<![a-z])", r"(?![a-z])"


def _words(alternatives: str) -> re.Pattern[str]:
    return re.compile(f"{_B}(?:{alternatives}){_E}", re.IGNORECASE)


# Taken out before anything is looked for
_NOT_DRUMS = re.compile(
    r"drums?\s*(?:&|\+|and|'?n'?)\s*bass|(?:log|steel|hang|tongue)[\s\-]?drums?|hat trick|hats off", re.IGNORECASE
)
_DRUM = _words(
    r"drums?|drum[\s\-]?(?:kits?|loops?|machine)|(?:bass|kick)[\s\-]?drums?|kicks?|kik|snares?|snr|hi[\s\-]?hats?|hats?|hh|"
    r"claps?|cymbals?|percussions?|percs?|rim[\s\-]?shots?|shakers?|tambourines?|congas?|bongos?|maracas?"
)
_DRUM_PREFIX = re.compile(r"(?:^|\s)DR[\s\-]")  # "DR Kick", "MO TB DR Stomp"; "Dr. Who" is not one
# "DRUM - ...", "Drums - ...": the maker's own category, whatever follows
_DRUM_CATEGORY = re.compile(r"^\s*(?:DR|drums?|perc|percussion)\s+-\s", re.IGNORECASE)
_BASS_DRUM = re.compile(r"bass[\s\-]?(?:kick[\s\-]?)?drums?", re.IGNORECASE)
_TONAL = _words(
    r"bass(?:es)?|subs?|reese|leads?|pads?|plucks?|keys?|pianos?|organs?|hammond|rhodes|clav|clavinet|bells?|chords?|"
    r"stabs?|strings?|brass|guitars?|cello|violin|vox|vocals?|choir|flute|harp|harpsichord|mallets?|marimba|kalimba|"
    r"metallophones?|vibes?|arps?"
)
# Folders of played sounds, where one drum word in a name is not enough: "Percussive Tonal/Perc Bottle"
_TONAL_FOLDER = _words(r"percussive|tonal|bowed|playable|synths?")
# "06 Percussive/RL Ace Kick": such a folder holds both, so only the name of a drum itself counts there, not "perc"
_PERCUSSIVE_FOLDER = _words(r"percussive")
_OTHER_TONAL_FOLDER = _words(r"tonal|bowed|playable|synths?")
_PLAIN_DRUM = _words(r"kicks?|snares?|hi[\s\-]?hats?|hats?|[co]hh|hh|bd|claps?|snaps?|toms|cymbals?|shakers?")
# The maker's short type: "BS Dust Kick", "XLNT-LD PERC Cowboy" (capitals only)
_TONAL_PREFIX = re.compile(r"(?:^(?:SY|KY|CH)|(?<![A-Za-z])(?:BA|BS|LD|PL|PD))[\s\-]")
_SAYS_DRUM = _words(r"drums?|bassdrums?|kickdrums?|drumkits?")


def _clean(text: str) -> str:
    return _NOT_DRUMS.sub(" ", text.replace("_", " "))


def _is_tonal(clean: str) -> bool:
    text = _BASS_DRUM.sub(" ", clean)
    return _TONAL.search(text) is not None or _TONAL_PREFIX.search(text) is not None


@lru_cache(maxsize=8192)
def _folder_kind(folder: str) -> tuple[bool, bool]:
    """(names drums, names another instrument) of one folder."""
    clean = _clean(folder)
    if _is_tonal(clean):
        return False, True
    if _DRUM.search(clean) is not None:
        return True, False
    return False, _TONAL_FOLDER.search(clean) is not None


def names_drum(name: str, folders: Sequence[str] = ()) -> bool:
    """`folders` from the library's root down to the preset."""
    clean = _clean(name)
    if _DRUM_CATEGORY.search(clean):
        return True
    says_drum = _DRUM.search(clean) is not None or _DRUM_PREFIX.search(clean) is not None
    if says_drum:
        if _is_tonal(clean):
            return False
        if _SAYS_DRUM.search(clean):
            return True
    kinds = [_folder_kind(folder) for folder in folders]
    if any(drums for drums, _ in kinds):
        return says_drum or not _is_tonal(clean)  # "PLUCK - Pretty Bells" in a drum pack
    if folders and not _is_tonal(clean) and _PLAIN_DRUM.search(clean) is not None:
        last = _clean(folders[-1])
        if _PERCUSSIVE_FOLDER.search(last) and not _OTHER_TONAL_FOLDER.search(last) and not _is_tonal(last):
            return True
    # "Scissor Kick" in a folder of leads
    return says_drum and not (kinds and kinds[-1][1])
