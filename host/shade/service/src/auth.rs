// SPDX-FileCopyrightText: 2026 Joseph Saiko <https://saiko.dev>
// SPDX-License-Identifier: GPL-3.0-only

//! Password checks against Windows' own accounts, local or domain, through
//! LogonUserW with a network logon: it proves the password without
//! creating an interactive logon, and needs no privilege.

use std::ptr;

use windows_sys::Win32::Foundation::{CloseHandle, GetLastError, LocalFree, HANDLE};
use windows_sys::Win32::Security::Authorization::ConvertSidToStringSidW;
use windows_sys::Win32::Security::{
    GetSidSubAuthority, GetSidSubAuthorityCount, GetTokenInformation, LogonUserW, LookupAccountNameW, TokenUser,
    LOGON32_LOGON_NETWORK, LOGON32_PROVIDER_DEFAULT, TOKEN_QUERY, TOKEN_USER,
};
use windows_sys::Win32::System::Threading::{GetCurrentProcess, OpenProcessToken};
use zeroize::Zeroizing;

/// Who signed in.
#[derive(Clone, Debug)]
pub struct Account {
    /// The name as the client gave it, for logs and SessionAccept.
    pub name: String,
    /// The SID in string form ("S-1-5-21-..."): the account's identity.
    pub sid: String,
    /// The SID's relative identifier: the "uid" tokens are bound to
    /// (gdp-spec.md §4.8).
    pub rid: u32,
}

fn wide(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

/// Splits "DOMAIN\user", "user@domain" (a UPN, passed whole) or a bare
/// "user" into what LogonUserW takes. A bare name is resolved as Windows'
/// own sign-in screen does (local accounts, then the machine's domain,
/// then trusted ones): on a domain-joined host it is usually a domain
/// account.
pub fn split_name(name: &str) -> (String, Option<String>) {
    if let Some((domain, user)) = name.split_once('\\') {
        (user.to_string(), Some(domain.to_string()))
    } else if name.contains('@') {
        (name.to_string(), None)
    } else {
        let domain = account_domain(name).unwrap_or_else(|| ".".to_string());
        (name.to_string(), Some(domain))
    }
}

/// The domain (or this machine's name, for a local account) that a bare
/// account name resolves to.
fn account_domain(name: &str) -> Option<String> {
    let name_w = wide(name);
    let mut sid = [0u8; 256];
    let mut sid_len = sid.len() as u32;
    let mut domain = [0u16; 256];
    let mut domain_len = domain.len() as u32;
    let mut kind = 0;
    let ok = unsafe {
        LookupAccountNameW(
            ptr::null(),
            name_w.as_ptr(),
            sid.as_mut_ptr().cast(),
            &mut sid_len,
            domain.as_mut_ptr(),
            &mut domain_len,
            &mut kind,
        )
    };
    if ok == 0 || domain_len == 0 {
        return None;
    }
    Some(String::from_utf16_lossy(&domain[..domain_len as usize]))
}

/// The user of a token: SID string and RID.
fn token_account(token: HANDLE) -> Option<(String, u32)> {
    unsafe {
        let mut len = 0u32;
        GetTokenInformation(token, TokenUser, ptr::null_mut(), 0, &mut len);
        if len == 0 {
            return None;
        }
        // u64s for the alignment TOKEN_USER needs.
        let mut buf = vec![0u64; (len as usize).div_ceil(8)];
        if GetTokenInformation(token, TokenUser, buf.as_mut_ptr().cast(), len, &mut len) == 0 {
            return None;
        }
        let sid = (*(buf.as_ptr() as *const TOKEN_USER)).User.Sid;
        let count = *GetSidSubAuthorityCount(sid);
        if count == 0 {
            return None;
        }
        let rid = *GetSidSubAuthority(sid, (count - 1) as u32);
        let mut text: *mut u16 = ptr::null_mut();
        if ConvertSidToStringSidW(sid, &mut text) == 0 {
            return None;
        }
        let mut n = 0;
        while *text.add(n) != 0 {
            n += 1;
        }
        let s = String::from_utf16_lossy(std::slice::from_raw_parts(text, n));
        LocalFree(text.cast());
        Some((s, rid))
    }
}

/// Checks `password` for `name`. Blocking: call it from spawn_blocking.
/// Every failure is just `None`: the lobby reports them all alike
/// (gdp-spec.md §4.5), and the reason goes to the log here.
pub fn check_password(name: &str, password: &Zeroizing<String>) -> Option<Account> {
    if name.is_empty() || name.len() > 256 {
        tracing::info!("sign-in refused: unusable account name");
        return None;
    }
    if password.is_empty() {
        tracing::info!("sign-in for {name:?} refused: empty password");
        return None;
    }
    let (user, domain) = split_name(name);
    tracing::debug!("signing {user:?} in against {:?}", domain.as_deref().unwrap_or("(UPN)"));
    let user_w = wide(&user);
    let domain_w = domain.as_deref().map(wide);
    let password_w = Zeroizing::new(wide(password));
    let mut token: HANDLE = ptr::null_mut();
    let ok = unsafe {
        LogonUserW(
            user_w.as_ptr(),
            domain_w.as_ref().map_or(ptr::null(), |d| d.as_ptr()),
            password_w.as_ptr(),
            LOGON32_LOGON_NETWORK,
            LOGON32_PROVIDER_DEFAULT,
            &mut token,
        )
    };
    if ok == 0 {
        tracing::info!(
            "sign-in for {name:?} as {}\\{user} refused (error {})",
            domain.as_deref().unwrap_or(""),
            unsafe { GetLastError() }
        );
        return None;
    }
    let account = token_account(token);
    unsafe { CloseHandle(token) };
    let (sid, rid) = account?;
    Some(Account { name: name.to_string(), sid, rid })
}

/// The account this process runs as.
pub fn current_account() -> Option<Account> {
    unsafe {
        let mut token: HANDLE = ptr::null_mut();
        if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut token) == 0 {
            return None;
        }
        let account = token_account(token);
        CloseHandle(token);
        let (sid, rid) = account?;
        Some(Account { name: std::env::var("USERNAME").unwrap_or_default(), sid, rid })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn names_split_into_user_and_domain() {
        assert_eq!(split_name(r"CORP\alice"), ("alice".into(), Some("CORP".into())));
        assert_eq!(split_name("alice@corp.example"), ("alice@corp.example".into(), None));
        // An account that exists nowhere falls back to the local database.
        assert_eq!(split_name("no-such-user-x7q"), ("no-such-user-x7q".into(), Some(".".into())));
    }

    #[test]
    fn a_bare_name_resolves_to_its_domain() {
        let me = std::env::var("USERNAME").unwrap();
        let (_, domain) = split_name(&me);
        assert_eq!(domain.as_deref(), std::env::var("USERDOMAIN").ok().as_deref());
    }

    #[test]
    fn this_process_has_an_account() {
        let a = current_account().expect("own token");
        assert!(a.sid.starts_with("S-1-"));
    }
}
