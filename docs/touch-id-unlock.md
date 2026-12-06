# Server Touch ID Unlock & Remote Password Entry

Orbit allows a server Mac equipped with Touch ID to unlock a locked client Mac and automatically type the client's macOS login password when an authentication dialog or terminal `sudo` prompt appears on the client.

## Security Model

- **Password never leaves the client**: The client's macOS login password is verified locally via `OpenDirectory` and stored only in the client's own Keychain (item name `Orbit screen unlock`), with `SecAccess` restricted to identically signed `Orbit` and `orbit-core` binaries.
- **One-time random token**: Only when TLS is enabled and a password is stored in the client Keychain does the client generate a one-time random token and send it to the server. After local Touch ID verification, the server returns that token; the client validates and immediately invalidates the token before typing the password locally. The server never sees the plaintext password.

## Trigger Modes

1. **Lock screen unlock (`State::Unlockable`)**
   - When the client detects a locked screen (`CGSSessionScreenIsLocked`), it reports `Unlockable` with a one-time token.
   - Moving the server cursor onto the client screen (or clicking on it) shows a lightweight, non-activating Touch ID prompt on the server. Once authenticated, the client wakes and types its password to unlock.

2. **Password dialog / `sudo` detection (`State::PasswordPrompt`)**
   - While unlocked, the client monitors macOS `IsSecureEventInputEnabled()` (enabled by system auth sheets, Keychain dialogs, terminal `sudo`, etc.).
   - Reports `PasswordPrompt` with a one-time token only on the **rising edge (`false -> true`)** to avoid repeatedly prompting for apps that hold Secure Input continuously.
   - If the cursor is currently on the client screen, the server shows the Touch ID prompt with a **10-second auto-timeout**:
     - Touch ID verified within 10s: server returns the token; client verifies it and types the password + Return with zero delay.
     - Timeout (10s), leaving the password field, or moving the cursor away: server silently dismisses the Touch ID prompt.

## Sequence Diagram

```mermaid
sequenceDiagram
    participant C as Client (No Touch ID)
    participant S as Server (Touch ID)

    Note over C: Enable "Unlock & enter password with server Touch ID"<br/>Store local password in client Keychain

    Note over C: Screen locked, or IsSecureEventInputEnabled() false -> true
    C->>S: kMsgDScreenLockState(Unlockable or PasswordPrompt, token)
    Note over S: Cursor on client -> show Touch ID prompt<br/>(10s auto-timeout for PasswordPrompt)

    alt Touch ID verified
        S->>C: kMsgCScreenUnlock(token)
        Note over C: Validate & invalidate one-time token<br/>Read local Keychain password and type + Return
    else Timeout / prompt closed / cursor left
        Note over S: Silently dismiss Touch ID prompt
    end
```

## Prerequisites

- The server Mac has Touch ID (built-in or Magic Keyboard with Touch ID).
- The client Mac enables "Unlock & enter password with server Touch ID" in the Orbit menu bar panel and saves its local login password once.
- Both Macs are connected over TLS.
