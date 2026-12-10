//! Receipt-time reporting of MatrixRTC call media keys. A registered hook is
//! told, per authenticated sender device, whether a call key failed the trust
//! requirement in force when the event was received. A refused key's content is
//! never exposed.

use std::{
    collections::HashMap,
    sync::{Arc, LazyLock, RwLock},
};

use matrix_sdk_common::deserialized_responses::EncryptionInfo;
use ruma::{DeviceId, OwnedDeviceId, OwnedUserId, UserId, events::AnyToDeviceEvent, serde::Raw};

const LEGACY_CALL_KEY: &str = "io.element.call.encryption_keys";
const STABLE_CALL_KEY: &str = "m.rtc.encryption_key";
const MAX_ID_LEN: usize = 512;

/// The live call a hook stamped on an event before decryption started. The app
/// uses it to reject a receipt that is no longer current.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CallKeyReceive {
    /// The room of the live call at receive time.
    pub room_id: String,
    /// The app's generation of the live call at receive time.
    pub call_generation: u64,
    /// The session lifecycle at receive time.
    pub lifecycle: u64,
}

/// Whether an authenticated call key passed the trust requirement.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CallKeyOutcome {
    /// The key was accepted and may be installed.
    Accepted,
    /// The sender device failed the trust requirement.
    TrustRefused,
}

/// Authenticated metadata of one call key receipt.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct CallKeyReceipt {
    /// Whether the key passed the trust requirement.
    pub outcome: CallKeyOutcome,
    /// The room the key names.
    pub room_id: String,
    /// The authenticated sender.
    pub sender: OwnedUserId,
    /// The authenticated sender device.
    pub device_id: OwnedDeviceId,
}

/// Receives the live-call context and the outcome of each authenticated call
/// key. Implementations must not log or persist key material; a receipt never
/// carries any.
pub trait CallKeyReceiptHook: Send + Sync {
    /// Return the live call context, or `None` when no call is live.
    fn begin(&self) -> Option<CallKeyReceive>;

    /// Report the authenticated outcome for the context from [`Self::begin`].
    fn finish(&self, receive: CallKeyReceive, receipt: CallKeyReceipt);
}

type HookKey = (OwnedUserId, OwnedDeviceId);

static HOOKS: LazyLock<RwLock<HashMap<HookKey, Arc<dyn CallKeyReceiptHook>>>> =
    LazyLock::new(Default::default);

/// Unregisters its hook on drop, unless a newer registration replaced it.
pub struct CallKeyReceiptRegistration {
    key: HookKey,
    hook: Arc<dyn CallKeyReceiptHook>,
}

impl std::fmt::Debug for CallKeyReceiptRegistration {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("CallKeyReceiptRegistration").field("key", &self.key).finish()
    }
}

impl Drop for CallKeyReceiptRegistration {
    fn drop(&mut self) {
        if let Ok(mut hooks) = HOOKS.write()
            && hooks.get(&self.key).is_some_and(|h| Arc::ptr_eq(h, &self.hook))
        {
            hooks.remove(&self.key);
        }
    }
}

/// Registers the hook for the machine of one account device.
pub fn register_call_key_receipt_hook(
    user_id: &UserId,
    device_id: &DeviceId,
    hook: Arc<dyn CallKeyReceiptHook>,
) -> CallKeyReceiptRegistration {
    let key = (user_id.to_owned(), device_id.to_owned());
    if let Ok(mut hooks) = HOOKS.write() {
        hooks.insert(key.clone(), Arc::clone(&hook));
    }
    CallKeyReceiptRegistration { key, hook }
}

/// A hook and the stamp it gave one event.
pub(crate) struct CallKeyReceiveScope {
    hook: Arc<dyn CallKeyReceiptHook>,
    receive: CallKeyReceive,
}

impl CallKeyReceiveScope {
    /// Capture the live call before any decryption work starts.
    pub(crate) fn begin(user_id: &UserId, device_id: &DeviceId) -> Option<Self> {
        let hook = HOOKS
            .read()
            .ok()?
            .get(&(user_id.to_owned(), device_id.to_owned()))
            .cloned()?;
        let receive = hook.begin()?;
        Some(Self { hook, receive })
    }

    pub(crate) fn finish(self, receipt: CallKeyReceipt) {
        self.hook.finish(self.receive, receipt);
    }
}

/// What an Olm-authenticated call key event says about its room and sender
/// device, or `None` for any other event.
pub(crate) fn call_key_receipt(
    event_type: &str,
    raw_event: &Raw<AnyToDeviceEvent>,
    encryption_info: &EncryptionInfo,
    outcome: CallKeyOutcome,
) -> Option<CallKeyReceipt> {
    if event_type != LEGACY_CALL_KEY && event_type != STABLE_CALL_KEY {
        return None;
    }
    let device_id = encryption_info.sender_device.clone()?;
    let content: serde_json::Value = raw_event.get_field("content").ok()??;
    let room_id = content.get("room_id")?.as_str()?;
    if room_id.is_empty() || room_id.len() > MAX_ID_LEN {
        return None;
    }
    if event_type == LEGACY_CALL_KEY {
        let claimed = content.get("member")?.get("claimed_device_id")?.as_str()?;
        if claimed != device_id.as_str() {
            return None;
        }
    }
    Some(CallKeyReceipt {
        outcome,
        room_id: room_id.to_owned(),
        sender: encryption_info.sender.clone(),
        device_id,
    })
}
