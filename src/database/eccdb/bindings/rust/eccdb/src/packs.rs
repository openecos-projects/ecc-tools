// SPDX-License-Identifier: MulanPSL-2.0

use std::slice;

use eccdb_sys as sys;

use crate::{
    error::{check, copy_string, count32, output, string_view},
    Database, Rect, Result,
};

pub use sys::eccdb_clock_tree_summary_t as ClockTreeSummary;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DrcViolation {
    pub bounds: Rect,
    pub violation_type: String,
    pub layer: String,
    pub net_indices: Vec<i32>,
    pub required_size: i32,
    pub is_routing: bool,
}

pub struct DrcPack<'db>(&'db Database);

impl DrcPack<'_> {
    pub fn count(&self) -> Result<u32> {
        // SAFETY: The handle and writable output slot are live.
        output(|out| unsafe { sys::eccdb_drc_pack_count(self.0.raw, out) })
    }

    pub fn get(&self, index: u32) -> Result<DrcViolation> {
        // SAFETY: The handle and writable output slot are live.
        let row = output(|out| unsafe { sys::eccdb_drc_pack_get(self.0.raw, index, out) })?;
        // SAFETY: The strings and nonempty array are copied before another call on this database.
        let (violation_type, layer, net_indices) = unsafe {
            let nets = if row.net_count == 0 {
                Vec::new()
            } else {
                slice::from_raw_parts(row.net_indices, row.net_count as usize).to_vec()
            };
            (copy_string(row.type_)?, copy_string(row.layer)?, nets)
        };
        Ok(DrcViolation {
            bounds: row.bounds.into(),
            violation_type,
            layer,
            net_indices,
            required_size: row.required_size,
            is_routing: row.is_routing != 0,
        })
    }

    pub fn add_violation(&self, violation: &DrcViolation) -> Result<()> {
        let row = sys::eccdb_drc_violation_t {
            bounds: violation.bounds.into(),
            type_: string_view(&violation.violation_type)?,
            layer: string_view(&violation.layer)?,
            net_indices: violation.net_indices.as_ptr(),
            net_count: count32(violation.net_indices.len())?,
            required_size: violation.required_size,
            is_routing: u8::from(violation.is_routing),
        };
        // SAFETY: The handle, row and its referenced strings and array are live.
        check(unsafe { sys::eccdb_drc_pack_add_violation(self.0.raw, &row) })
    }

    pub fn clear(&self) -> Result<()> {
        // SAFETY: The database handle is live.
        check(unsafe { sys::eccdb_drc_pack_clear(self.0.raw) })
    }
}

pub struct ClockTreePack<'db>(&'db Database);

impl ClockTreePack<'_> {
    pub fn summary(&self) -> Result<ClockTreeSummary> {
        // SAFETY: The handle and writable output slot are live.
        output(|out| unsafe { sys::eccdb_clock_tree_pack_summary(self.0.raw, out) })
    }

    pub fn clear(&self) -> Result<()> {
        // SAFETY: The database handle is live.
        check(unsafe { sys::eccdb_clock_tree_pack_clear(self.0.raw) })
    }
}

impl Database {
    pub fn drc_pack(&self) -> DrcPack<'_> {
        DrcPack(self)
    }

    pub fn clock_tree_pack(&self) -> ClockTreePack<'_> {
        ClockTreePack(self)
    }
}
