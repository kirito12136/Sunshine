# SPDX-License-Identifier: GPL-3.0-only
"""Require the production adapter suite even when other filtered tests pass."""

import sys
from xml.etree import ElementTree

REQUIRED = {
    "BackgroundWorkerPollsAndStopsWhileIdle",
    "StoppedDeviceReopensAfterBoundedRetries",
    "NegotiatedModelAndManualOverride",
    "RejectsInvalidSlotsAndFailedCreates",
    "RecoveryReplaysLatestStateAfterBusy",
    "StatusAndFailedReplayRespectBackoff",
    "MotionOnlyWakeAndRebind",
    "TouchAndBatterySurviveResetWithoutStuckContacts",
    "InvalidHandleRestoresBothControllers",
    "FailedReleaseDoesNotInvalidateSibling",
    "FeedbackHonorsPayloadTypeAndSize",
}


def verify(path):
    """Fail closed for missing tests, duplicate names and incomplete runs."""
    cases = ElementTree.parse(path).findall(".//testcase[@classname='OpenVhfAdapterTest']")
    passed = set()
    for case in cases:
        name = case.attrib["name"]
        if (name in passed or case.get("status") != "run" or case.get("result") != "completed"
                or any(case.find(element) is not None for element in ("failure", "error", "skipped"))):
            raise ValueError(f"Invalid OpenVhfAdapterTest result for {name}")
        passed.add(name)
    if REQUIRED - passed:
        raise ValueError(f"Missing OpenVhfAdapterTest cases: {sorted(REQUIRED - passed)}")
    print(f"Verified {len(passed)} OpenVhfAdapterTest cases")


if __name__ == "__main__":
    verify(sys.argv[1])
