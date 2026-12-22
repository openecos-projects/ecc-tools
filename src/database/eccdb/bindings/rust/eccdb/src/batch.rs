// SPDX-License-Identifier: MulanPSL-2.0

use std::{ptr, slice};

use eccdb_sys as sys;

use crate::{
    error::{check, output},
    Database, EccdbError, InstanceId, Orient, Result,
};

/// The caller must supply an initialized array owned by owner for its entire borrow.
pub(crate) unsafe fn owned_slice<T, O>(_owner: &O, data: *const T, len: usize) -> &[T] {
    if len == 0 {
        return &[];
    }
    // SAFETY: Nonempty arrays are valid and immutable for the owner's borrow.
    unsafe { slice::from_raw_parts(data, len) }
}

macro_rules! batch_owner {
    ($name:ident, $handle:ident, $view:ident, $release:ident) => {
        pub struct $name {
            handle: *mut sys::$handle,
            view: sys::$view,
        }

        impl Drop for $name {
            fn drop(&mut self) {
                // SAFETY: This is the unique owner of the batch handle.
                unsafe { sys::$release(self.handle) }
            }
        }
    };
}

batch_owner!(
    PlacementBatch,
    eccdb_placement_batch_t,
    eccdb_placement_arrays_view_t,
    eccdb_placement_batch_release
);
batch_owner!(
    InstanceViewBatch,
    eccdb_instance_view_batch_t,
    eccdb_instance_view_t,
    eccdb_instance_view_batch_release
);
/// Columnar placement data borrowed from a snapshot.
pub struct PlacementColumns<'a> {
    view: &'a sys::eccdb_placement_arrays_view_t,
}

macro_rules! placement_column {
    ($name:ident, $field:ident, $ty:ty) => {
        pub fn $name(&self) -> &'a [$ty] {
            // SAFETY: The snapshot owns count initialized elements in this column.
            unsafe { owned_slice(self.view, self.view.$field, self.view.count as usize) }
        }
    };
}

impl<'a> PlacementColumns<'a> {
    /// Tokens in the originating database. Use instance_id to recover a typed ID.
    pub fn instance_ids(&self) -> &'a [u64] {
        // SAFETY: The snapshot owns count initialized IDs.
        unsafe { owned_slice(self.view, self.view.instance_ids, self.view.count as usize) }
    }

    pub fn instance_id(&self, index: usize) -> Option<InstanceId> {
        self.instance_ids().get(index).map(|&raw| {
            InstanceId(sys::eccdb_instance_id_t {
                raw,
                db_cookie: self.view.db_cookie,
            })
        })
    }

    pub fn revision(&self) -> u64 {
        self.view.revision
    }

    placement_column!(x, x, i32);
    placement_column!(y, y, i32);
    placement_column!(width, width, i32);
    placement_column!(height, height, i32);
    placement_column!(orientations, orient, u8);
    placement_column!(statuses, status, u8);
}

impl PlacementBatch {
    pub fn columns(&self) -> PlacementColumns<'_> {
        PlacementColumns { view: &self.view }
    }
}

impl InstanceViewBatch {
    pub fn placement(&self) -> PlacementColumns<'_> {
        PlacementColumns {
            view: &self.view.placement,
        }
    }

    pub fn master_ids(&self) -> &[u64] {
        // SAFETY: The batch owns one master token per placement.
        unsafe {
            owned_slice(
                self,
                self.view.master_ids,
                self.view.placement.count as usize,
            )
        }
    }

    pub fn name_offsets(&self) -> &[i32] {
        // SAFETY: The batch owns count+1 offsets, including the arena length.
        unsafe {
            owned_slice(
                self,
                self.view.name_offsets,
                self.view.placement.count as usize + 1,
            )
        }
    }

    pub fn name_bytes(&self) -> &[u8] {
        let len = self.name_offsets()[self.view.placement.count as usize];
        // SAFETY: The last offset is the initialized length of the byte arena.
        unsafe { owned_slice(self, self.view.names.cast(), len as usize) }
    }

    pub fn name(&self, index: usize) -> Option<&[u8]> {
        let [start, end, ..] = self.name_offsets().get(index..)? else {
            return None;
        };
        self.name_bytes().get(*start as usize..*end as usize)
    }
}

impl Database {
    pub fn export_placement_batch(&self) -> Result<PlacementBatch> {
        let mut view = Default::default();
        // SAFETY: The database handle and writable output slots are live.
        let handle =
            output(|out| unsafe { sys::eccdb_export_placement_batch(self.raw, out, &mut view) })?;
        Ok(PlacementBatch { handle, view })
    }

    pub fn export_instance_view_batch(&self) -> Result<InstanceViewBatch> {
        let mut view = Default::default();
        // SAFETY: The database handle and writable output slots are live.
        let handle = output(|out| unsafe {
            sys::eccdb_export_instance_view_batch(self.raw, out, &mut view)
        })?;
        Ok(InstanceViewBatch { handle, view })
    }

    /// Applies one coordinate pair per instance in the snapshot, in column order.
    /// When orientations is absent, each instance keeps its current orientation.
    pub fn apply_placement_batch(
        &self,
        batch: &PlacementBatch,
        x: &[i32],
        y: &[i32],
        orientations: Option<&[Orient]>,
    ) -> Result<()> {
        let count = batch.view.count;
        let len = count as usize;
        if x.len() != len
            || y.len() != len
            || orientations.is_some_and(|values| values.len() != len)
        {
            return Err(EccdbError::InvalidArgument(
                "placement column lengths differ".into(),
            ));
        }

        if let Some(first) = batch.columns().instance_id(0) {
            // The apply ABI accepts bare tokens. Validate the shared cookie before
            // passing the column, so a token from another database cannot alias.
            // SAFETY: self is live and output supplies a writable record.
            output(|out| unsafe { sys::eccdb_get_instance(self.raw, first.0, out) })?;
        }
        let orient = orientations.map_or(ptr::null(), |values| values.as_ptr().cast::<u8>());
        // SAFETY: Each input column has count entries, and Orient is transparent over u8.
        check(unsafe {
            sys::eccdb_apply_placement_batch(
                self.raw,
                count,
                batch.view.instance_ids,
                x.as_ptr(),
                y.as_ptr(),
                orient,
            )
        })
    }
}
