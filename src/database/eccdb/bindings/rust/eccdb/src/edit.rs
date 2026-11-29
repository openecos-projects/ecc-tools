// SPDX-License-Identifier: MulanPSL-2.0

use std::{ops::Deref, ptr};

use eccdb_sys as sys;

use crate::{
    batch::owned_slice,
    error::{check, output},
    Database, InstanceId, Point, Result,
};

/// A database transaction that rolls back when dropped before commit.
#[must_use = "a dropped transaction rolls back"]
pub struct Transaction<'db> {
    db: &'db mut Database,
    handle: *mut sys::eccdb_tx_t,
}

impl Deref for Transaction<'_> {
    type Target = Database;

    fn deref(&self) -> &Database {
        self.db
    }
}

impl Transaction<'_> {
    pub fn commit(mut self) -> Result<()> {
        // SAFETY: The transaction holds a live database on the owner thread.
        check(unsafe { sys::eccdb_tx_commit(self.handle) })?;
        self.handle = ptr::null_mut();
        Ok(())
    }
}

impl Drop for Transaction<'_> {
    fn drop(&mut self) {
        if !self.handle.is_null() {
            // SAFETY: The transaction is still active on the owner thread.
            unsafe { sys::eccdb_tx_rollback(self.handle) };
        }
    }
}

/// A set of pending moves over a particular revision. Database writes on the
/// same thread can advance that revision and make a pending edit conflict.
#[must_use = "a dropped edit session aborts its pending moves"]
pub struct EditSession<'db> {
    _db: &'db Database,
    handle: *mut sys::eccdb_edit_session_t,
}

impl EditSession<'_> {
    pub fn move_instance(&mut self, id: InstanceId, dx: i32, dy: i32) -> Result<()> {
        // SAFETY: The edit session is live; EccDB validates the ID.
        check(unsafe { sys::eccdb_edit_move_instance(self.handle, id.0, dx, dy) })
    }

    pub fn commit(mut self) -> Result<DeltaEvents> {
        let mut count = 0;
        let mut events = ptr::null();
        // SAFETY: The edit session and writable output slots are live.
        check(unsafe { sys::eccdb_edit_session_commit(self.handle, &mut count, &mut events) })?;
        self.handle = ptr::null_mut();
        Ok(DeltaEvents { events, count })
    }
}

impl Drop for EditSession<'_> {
    fn drop(&mut self) {
        if !self.handle.is_null() {
            // SAFETY: The edit session remains live until commit succeeds or abort.
            unsafe { sys::eccdb_edit_session_abort(self.handle) };
        }
    }
}

#[repr(transparent)]
#[derive(Debug, Clone, Copy)]
pub struct DeltaEvent(sys::eccdb_delta_event_t);

impl DeltaEvent {
    pub fn instance(self) -> InstanceId {
        InstanceId(self.0.instance)
    }

    pub fn before(self) -> Point {
        self.0.before.into()
    }

    pub fn after(self) -> Point {
        self.0.after.into()
    }

    pub fn kind(self) -> u8 {
        self.0.kind
    }
}

/// Owns the committed delta buffer independently of the database.
pub struct DeltaEvents {
    events: *const sys::eccdb_delta_event_t,
    count: u32,
}

impl DeltaEvents {
    pub fn as_slice(&self) -> &[DeltaEvent] {
        // SAFETY: DeltaEvent is transparent over the owned, immutable C records.
        unsafe { owned_slice(self, self.events.cast(), self.count as usize) }
    }
}

impl Drop for DeltaEvents {
    fn drop(&mut self) {
        // SAFETY: This is the unique owner of the delta buffer; null is allowed.
        unsafe { sys::eccdb_delta_events_release(self.events) }
    }
}

impl Database {
    pub fn transaction(&mut self) -> Result<Transaction<'_>> {
        // SAFETY: The database handle and writable output slot are live.
        let handle = output(|out| unsafe { sys::eccdb_tx_begin(self.raw, out) })?;
        Ok(Transaction { db: self, handle })
    }

    pub fn edit_session(&self, expected_revision: u64) -> Result<EditSession<'_>> {
        // SAFETY: The database handle and writable output slot are live.
        let handle = output(|out| unsafe {
            sys::eccdb_edit_session_begin(self.raw, expected_revision, out)
        })?;
        Ok(EditSession { _db: self, handle })
    }
}
