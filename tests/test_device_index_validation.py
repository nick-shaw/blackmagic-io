"""
A negative device index must fail initialisation cleanly rather than crash.

Runs without hardware: the index is rejected before any device is enumerated.
"""

import decklink_io


def test_output_rejects_negative_device_index():
    output = decklink_io.DeckLinkOutput()
    assert output.initialize(-1) is False


def test_input_rejects_negative_device_index():
    capture = decklink_io.DeckLinkInput()
    assert capture.initialize(-1) is False
