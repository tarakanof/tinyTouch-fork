"""Check the non-interactive input path the macOS app uses."""

import importlib.util
import io
import json
from contextlib import redirect_stdout
from pathlib import Path
import unittest
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("app_mode_cli", ROOT / "macos/cli.py")
cli = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(cli)


class AppModeTests(unittest.TestCase):
    def setUp(self):
        self.enterContext(mock.patch.object(cli, "APP_MODE", True))

    def test_secrets_are_read_one_line_at_a_time_from_stdin(self):
        with mock.patch.object(cli.sys, "stdin", io.StringIO(" spaced pass \nsecond\n")):
            self.assertEqual(cli.read_secret("Password: "), " spaced pass ")
            self.assertEqual(cli.read_secret("Password: "), "second")

    def test_missing_secret_line_is_an_error(self):
        for data in ("", "unterminated"):
            with self.subTest(data=data), mock.patch.object(cli.sys, "stdin", io.StringIO(data)):
                with self.assertRaises(cli.ToolError):
                    cli.read_secret("Password: ")

    def test_password_prompt_reads_once_because_the_app_confirms(self):
        with mock.patch.object(cli.sys, "stdin", io.StringIO("hunter2\n")):
            self.assertEqual(cli.prompt_hid_password(), "hunter2")
        with mock.patch.object(cli.sys, "stdin", io.StringIO("\n")):
            with self.assertRaises(cli.ToolError):
                cli.prompt_hid_password()

    def test_choices_take_their_default(self):
        self.assertEqual(cli.ask("Identity [1]: "), "")

    def test_events_are_json_lines(self):
        output = io.StringIO()
        with redirect_stdout(output):
            cli.app_event("reconnect_needed", mode="hid")
        prefix, payload = output.getvalue().strip().split(" ", 1)
        self.assertEqual(prefix, "@tinytouch")
        self.assertEqual(json.loads(payload), {"event": "reconnect_needed", "mode": "hid"})

    def test_pairing_uses_system_authorization_for_current_user(self):
        import pwd

        identity = "A" * 40
        with redirect_stdout(io.StringIO()), mock.patch.dict(cli.os.environ, {"USER": "other"}):
            command = cli.pairing_command(identity)
        self.assertEqual(command[:2], ["/usr/bin/osascript", "-e"])
        self.assertIn("with administrator privileges", command[2])
        self.assertEqual(command[3:], [pwd.getpwuid(cli.os.getuid()).pw_name, identity])

    def test_pairing_verifies_the_same_account(self):
        with mock.patch.dict(cli.os.environ, {"USER": "other", "LOGNAME": "other"}), \
                mock.patch.object(cli.subprocess, "run", return_value=mock.Mock(returncode=0, stdout="")) as run:
            cli.user_piv_identities()
            self.assertEqual(run.call_args.args[0][-1], cli.pairing_command("A" * 40)[-2])

    def test_pairing_preserves_card_proof_diagnostic(self):
        with mock.patch.object(cli.subprocess, "Popen") as launch:
            process = launch.return_value.__enter__.return_value
            process.stdout.readline.return_value = "ready\n"
            process.communicate.return_value = ("", "execution error: CryptoTokenKit error -8")
            process.returncode = 1
            with cli.authorize_pairing("A" * 40) as pair:
                with self.assertRaisesRegex(cli.ToolError, "CryptoTokenKit error -8"):
                    pair()

    def test_pairing_preserves_other_diagnostics_without_script_wrapper(self):
        error = cli.pairing_error("12:34: execution error: Account unavailable (1)\n")
        self.assertEqual(str(error), "Account unavailable")

    @unittest.skipUnless(cli.sys.platform == "darwin", "needs macOS scripting additions")
    def test_unprivileged_pairing_handshake(self):
        script = cli.PAIR_SCRIPT.replace(" with administrator privileges", "").replace(
            "/usr/sbin/sc_auth", "/bin/echo"
        )
        with mock.patch.object(cli, "PAIR_SCRIPT", script):
            with cli.authorize_pairing("A" * 40) as pair:
                result = pair()
        self.assertEqual(result.stdout.strip(), f"pair -u {cli.pairing_user()} -h {'A' * 40}")

    def test_pairing_rejects_invalid_identity(self):
        with self.assertRaises(cli.ToolError):
            cli.pairing_command("not a hash")


if __name__ == "__main__":
    unittest.main()
