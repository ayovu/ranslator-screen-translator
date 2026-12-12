# Security

Selected text goes to the configured translation provider. Automatic mode can use
an online provider when Ollama is unavailable; choose Ollama explicitly for local
translation. A coding CLI may call a cloud model despite running locally.

Keep API tokens, provider profiles, proxy passwords, private screenshots, and runtime
credentials out of issues, pull requests, and source archives. Report bugs using synthetic text
and a redacted configuration. Ranslator does not need your account tokens to reproduce UI, OCR,
capture, or process cancellation defects.

Provider API keys and manual proxy passwords are stored in your system keyring (Freedesktop
Secret Service on Linux, Keychain on macOS, Credential Manager on Windows) when available, and are
never sent back to the UI or written to logs or `--doctor` output. If no keyring is available,
Ranslator asks for explicit confirmation before writing a secret to `config.json` (mode `0600`),
or you can supply secrets via environment variables. Manual SOCKS5 proxies resolve target hostnames
through the proxy (`socks5h`) to avoid local DNS leaks, and authenticated proxy URLs are never
forwarded into child-process command-line arguments.

By default, Ranslator performs a quiet check against GitHub Releases (`api.github.com`) at most
once every 24 hours (with `ETag` caching and a generic `Ranslator/<version>` User-Agent) to notify
you of newer versions. No user data or unique identifiers are sent, release notes are rendered as
plain text, and release links are strictly restricted to this repository's GitHub Releases URLs.
You can turn off automatic update checks in **Settings → Startup → Updates**.

Flatpak's host-command permission lets an explicitly selected CLI run outside the
sandbox. Review that permission before installing. Host CLI execution uses your
existing login, a private temporary working directory, and bounded processes.
It does not provide a sandbox for an arbitrary custom executable.

Selection access is enabled only while a listener is armed. Screenshot recognition
is local; only the selected words go to the translation provider. Experimental
context translation is a proposal and is not implemented.

For a vulnerability involving private data or command execution, use the hosting
repository's private vulnerability reporting facility if enabled, or the
maintainer's published private contact. Do not publish secrets or an exploit
against another person's installation. No reporting address is invented here;
the project owner must configure it when publishing the repository.
