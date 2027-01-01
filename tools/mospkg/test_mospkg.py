#!/usr/bin/env python3
"""Tests for the mospkg manifest validation.

Run: python tools/mospkg/test_mospkg.py
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import mospkg  # noqa: E402


def manifest(permissions):
    return {
        "id": "notes",
        "name": "Notes",
        "nameEn": "Notes",
        "version": "1.0.0",
        "abiVersion": 2,
        "entry": "notes.elf",
        "permissions": permissions,
    }


class DescriptionTests(unittest.TestCase):
    def test_native_buffer_limits(self):
        for key in ("description", "descriptionEn"):
            doc = manifest([])
            doc[key] = "\u7b14" * 31 + "ab"
            self.assertTrue(mospkg.validate_manifest(doc))
            for invalid in ("\u7b14" * 32, "x" * 96, 123):
                with self.subTest(key=key, value=invalid), self.assertRaises(SystemExit):
                    mospkg.validate_manifest({**doc, key: invalid})


class PermissionTests(unittest.TestCase):
    def test_known_permissions_unchanged(self):
        self.assertTrue(
            {"net", "shared-storage", "audio", "power", "notify", "vibrate",
             "tasks", "secrets"} <= mospkg.PERMISSIONS)

    def test_user_permissions_declared(self):
        self.assertIn("user-read", mospkg.PERMISSIONS)
        self.assertIn("user-write", mospkg.PERMISSIONS)

    def test_user_read_valid(self):
        self.assertTrue(mospkg.validate_manifest(manifest(["user-read"])))

    def test_user_write_valid(self):
        self.assertTrue(mospkg.validate_manifest(manifest(["user-write"])))

    def test_user_read_and_write_with_others_valid(self):
        self.assertTrue(
            mospkg.validate_manifest(
                manifest(["user-read", "user-write", "shared-storage", "net"])))

    def test_unknown_user_permission_rejected(self):
        with self.assertRaises(SystemExit):
            mospkg.validate_manifest(manifest(["user-delete"]))

    def test_old_permission_still_rejected(self):
        with self.assertRaises(SystemExit):
            mospkg.validate_manifest(manifest(["root"]))

    def test_permissions_must_be_a_list_of_strings(self):
        with self.assertRaises(SystemExit):
            mospkg.validate_manifest(manifest(["user-read", 3]))


class IntentDeclarationTests(unittest.TestCase):
    def test_old_manifest_remains_valid(self):
        self.assertTrue(mospkg.validate_manifest(manifest([])))

    def test_known_actions_and_empty_declarations(self):
        for actions in ([], sorted(mospkg.INTENT_ACTIONS)):
            value = manifest([])
            value["intents"] = actions
            self.assertTrue(mospkg.validate_manifest(value))

    def test_malformed_unknown_and_duplicate_declarations_rejected(self):
        for actions in (None, "dial", {}, [3], [["dial"]], ["send-sms"], ["dial", "dial"]):
            with self.subTest(actions=actions), self.assertRaises(SystemExit):
                value = manifest([])
                value["intents"] = actions
                mospkg.validate_manifest(value)


if __name__ == "__main__":
    unittest.main(verbosity=2)
