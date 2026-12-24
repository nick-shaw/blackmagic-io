"""
A negative device index must fail initialisation cleanly rather than crash.

Runs without hardware: the index is rejected before any device is enumerated.
"""

from antler_io import _decklink


def test_output_rejects_negative_device_index():
    output = _decklink.DeckLinkOutput()
    assert output.initialize(-1) is False


def test_input_rejects_negative_device_index():
    capture = _decklink.DeckLinkInput()
    assert capture.initialize(-1) is False
