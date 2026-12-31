//! Where the S3 secret key is kept: the login Keychain, never a file of ours. The page can set
//! one but not read it back.

use std::collections::HashMap;
use std::sync::Mutex;

/// Secrets by the access key ID they go with.
pub trait Secrets: Send + Sync {
    fn get(&self, id: &str) -> Result<Option<String>, String>;
    fn set(&self, id: &str, secret: &str) -> Result<(), String>;
    fn forget(&self, id: &str) -> Result<(), String>;
}

/// The login Keychain, under this name.
pub struct Keychain;

#[cfg(target_os = "macos")]
mod keychain {
    use security_framework::base::Error;
    use security_framework::passwords;

    const NAME: &str = "Hindsight: Amazon S3 secret key";
    /// `errSecItemNotFound`.
    const NOT_FOUND: i32 = -25300;

    fn said(e: &Error) -> String {
        format!("the Keychain said: {e}")
    }

    impl super::Secrets for super::Keychain {
        fn get(&self, id: &str) -> Result<Option<String>, String> {
            match passwords::get_generic_password(NAME, id) {
                Ok(secret) => String::from_utf8(secret)
                    .map(Some)
                    .map_err(|_| "the Keychain's copy isn't text".into()),
                Err(e) if e.code() == NOT_FOUND => Ok(None),
                Err(e) => Err(said(&e)),
            }
        }
        fn set(&self, id: &str, secret: &str) -> Result<(), String> {
            passwords::set_generic_password(NAME, id, secret.as_bytes()).map_err(|e| said(&e))
        }
        fn forget(&self, id: &str) -> Result<(), String> {
            match passwords::delete_generic_password(NAME, id) {
                Err(e) if e.code() != NOT_FOUND => Err(said(&e)),
                _ => Ok(()),
            }
        }
    }
}

#[cfg(not(target_os = "macos"))]
impl Secrets for Keychain {
    fn get(&self, _: &str) -> Result<Option<String>, String> {
        Ok(None)
    }
    fn set(&self, _: &str, _: &str) -> Result<(), String> {
        Err("there's no Keychain here".into())
    }
    fn forget(&self, _: &str) -> Result<(), String> {
        Ok(())
    }
}

/// Kept only while this runs, for tests and `serve`.
#[derive(Default)]
pub struct Remembered(Mutex<HashMap<String, String>>);

impl Secrets for Remembered {
    fn get(&self, id: &str) -> Result<Option<String>, String> {
        Ok(self.0.lock().unwrap().get(id).cloned())
    }
    fn set(&self, id: &str, secret: &str) -> Result<(), String> {
        self.0.lock().unwrap().insert(id.into(), secret.into());
        Ok(())
    }
    fn forget(&self, id: &str) -> Result<(), String> {
        self.0.lock().unwrap().remove(id);
        Ok(())
    }
}

#[cfg(all(test, target_os = "macos"))]
mod tests {
    use super::*;

    /// Writes to the login Keychain, so only when asked: `cargo test -- --ignored keychain`.
    #[test]
    #[ignore]
    fn the_keychain_keeps_changes_and_forgets_one() {
        let id = "HINDSIGHTTESTONLY000";
        assert_eq!(Keychain.get(id), Ok(None));
        Keychain.set(id, "first").unwrap();
        Keychain.set(id, "second").unwrap();
        let kept = Keychain.get(id);
        Keychain.forget(id).unwrap();
        assert_eq!(kept, Ok(Some("second".into())));
        assert_eq!(Keychain.get(id), Ok(None));
        assert_eq!(Keychain.forget(id), Ok(()));
    }
}
