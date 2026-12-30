// SPDX-License-Identifier: MulanPSL-2.0

use eccdb_sys as sys;

use crate::{
    error::{copy_string, output, string_view},
    Database, LayerId, MasterId, Rect, Result, ViaId,
};

#[derive(Debug, Clone)]
pub struct TechLayerInfo {
    pub id: LayerId,
    pub name: String,
    pub order: u32,
    pub flags: u32,
    pub kind: u8,
    pub direction: u8,
    pub width: i32,
    pub pitch_x: i32,
    pub pitch_y: i32,
}

impl TechLayerInfo {
    // The string must still be live from a successful lookup.
    unsafe fn copy(row: sys::eccdb_tech_layer_info_t) -> Result<Self> {
        Ok(Self {
            id: LayerId(row.id),
            // SAFETY: The caller guarantees the view is live.
            name: unsafe { copy_string(row.name) }?,
            order: row.order,
            flags: row.flags,
            kind: row.kind,
            direction: row.direction,
            width: row.width,
            pitch_x: row.pitch_x,
            pitch_y: row.pitch_y,
        })
    }
}

#[derive(Debug, Clone)]
pub struct ViaMasterInfo {
    pub id: ViaId,
    pub name: String,
    pub bounds: Rect,
    pub resistance: f64,
    pub flags: u32,
    pub generated: bool,
}

#[derive(Debug, Clone)]
pub struct SiteInfo {
    pub name: String,
    pub width: i32,
    pub height: i32,
    pub site_class: u8,
}

#[derive(Debug, Clone)]
pub struct CellMasterInfo {
    pub id: MasterId,
    pub name: String,
    pub width: u32,
    pub height: u32,
    pub origin_x: i64,
    pub origin_y: i64,
    pub master_type: u8,
}

impl CellMasterInfo {
    // The string must still be live from a successful lookup.
    unsafe fn copy(row: sys::eccdb_cell_master_info_t) -> Result<Self> {
        Ok(Self {
            id: MasterId(row.id),
            // SAFETY: The caller guarantees the view is live.
            name: unsafe { copy_string(row.name) }?,
            width: row.width,
            height: row.height,
            origin_x: row.origin_x,
            origin_y: row.origin_y,
            master_type: row.type_,
        })
    }
}

#[derive(Debug, Clone)]
pub struct MasterTermInfo {
    pub name: String,
    pub port_count: u32,
    pub direction: u8,
    pub use_kind: u8,
    pub shape: u8,
}

macro_rules! count {
    ($method:ident, $ffi:ident) => {
        pub fn $method(&self) -> Result<u32> {
            // SAFETY: The handle and writable output slot are live.
            output(|out| unsafe { sys::$ffi(self.raw, out) })
        }
    };
}

impl Database {
    count!(tech_layer_count, eccdb_tech_layer_count);
    count!(tech_via_master_count, eccdb_tech_via_master_count);
    count!(lib_site_count, eccdb_lib_site_count);
    count!(lib_cell_master_count, eccdb_lib_cell_master_count);

    pub fn tech_layer_at(&self, index: u32) -> Result<TechLayerInfo> {
        // SAFETY: The handle and writable output slot are live.
        let row = output(|out| unsafe { sys::eccdb_tech_layer_at(self.raw, index, out) })?;
        // SAFETY: The string is copied before another call on self.
        unsafe { TechLayerInfo::copy(row) }
    }

    pub fn tech_layer_by_name(&self, name: &str) -> Result<TechLayerInfo> {
        let name = string_view(name)?;
        // SAFETY: The handle, input string and writable output slot are live.
        let row = output(|out| unsafe { sys::eccdb_tech_layer_by_name(self.raw, name, out) })?;
        // SAFETY: The string is copied before another call on self.
        unsafe { TechLayerInfo::copy(row) }
    }

    pub fn tech_via_master_at(&self, index: u32) -> Result<ViaMasterInfo> {
        // SAFETY: The handle and writable output slot are live.
        let row = output(|out| unsafe { sys::eccdb_tech_via_master_at(self.raw, index, out) })?;
        Ok(ViaMasterInfo {
            id: ViaId(row.id),
            // SAFETY: The string is copied before another call on self.
            name: unsafe { copy_string(row.name) }?,
            bounds: row.bounds.into(),
            resistance: row.resistance,
            flags: row.flags,
            generated: row.generated != 0,
        })
    }

    pub fn lib_site_at(&self, index: u32) -> Result<SiteInfo> {
        // SAFETY: The handle and writable output slot are live.
        let row = output(|out| unsafe { sys::eccdb_lib_site_at(self.raw, index, out) })?;
        Ok(SiteInfo {
            // SAFETY: The string is copied before another call on self.
            name: unsafe { copy_string(row.name) }?,
            width: row.width,
            height: row.height,
            site_class: row.site_class,
        })
    }

    pub fn lib_cell_master_at(&self, index: u32) -> Result<CellMasterInfo> {
        // SAFETY: The handle and writable output slot are live.
        let row = output(|out| unsafe { sys::eccdb_lib_cell_master_at(self.raw, index, out) })?;
        // SAFETY: The string is copied before another call on self.
        unsafe { CellMasterInfo::copy(row) }
    }

    pub fn lib_cell_master_by_name(&self, name: &str) -> Result<CellMasterInfo> {
        let name = string_view(name)?;
        // SAFETY: The handle, input string and writable output slot are live.
        let row = output(|out| unsafe { sys::eccdb_lib_cell_master_by_name(self.raw, name, out) })?;
        // SAFETY: The string is copied before another call on self.
        unsafe { CellMasterInfo::copy(row) }
    }

    pub fn lib_master_term_count(&self, master: MasterId) -> Result<u32> {
        // SAFETY: The handle and writable output slot are live; the ABI validates master.
        output(|out| unsafe { sys::eccdb_lib_master_term_count(self.raw, master.0, out) })
    }

    pub fn lib_master_term_at(&self, master: MasterId, index: u32) -> Result<MasterTermInfo> {
        // SAFETY: The handle and writable output slot are live; the ABI validates master.
        let row =
            output(|out| unsafe { sys::eccdb_lib_master_term_at(self.raw, master.0, index, out) })?;
        Ok(MasterTermInfo {
            // SAFETY: The string is copied before another call on self.
            name: unsafe { copy_string(row.name) }?,
            port_count: row.port_count,
            direction: row.direction,
            use_kind: row.use_,
            shape: row.shape,
        })
    }
}
