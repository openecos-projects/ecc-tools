// SPDX-License-Identifier: MulanPSL-2.0

use eccdb_sys as sys;

use crate::{
    error::{check, copy_string, output, string_view},
    Database, InstanceId, MasterId, NetId, Orient, PlacementStatus, Point, Rect, Result,
};

#[derive(Debug, Clone)]
pub struct RowInfo {
    pub name: String,
    pub site_name: String,
    pub origin: Point,
    pub bounds: Rect,
    pub orient: Orient,
}

#[derive(Debug, Clone)]
pub struct InstanceInfo {
    pub id: InstanceId,
    pub master: MasterId,
    pub name: String,
    pub origin: Point,
    pub orient: Orient,
    pub status: PlacementStatus,
}

macro_rules! count {
    ($method:ident, $ffi:ident, $ty:ty) => {
        pub fn $method(&self) -> Result<$ty> {
            // SAFETY: The handle and writable output slot are live.
            output(|out| unsafe { sys::$ffi(self.raw, out) })
        }
    };
}

impl Database {
    count!(row_count, eccdb_row_count, u32);
    count!(instance_count, eccdb_instance_count, u32);
    count!(net_count, eccdb_net_count, u32);
    count!(block_term_count, eccdb_block_term_count, u32);
    count!(wire_count, eccdb_wire_count, u64);
    count!(compact_segment_count, eccdb_compact_segment_count, u64);
    count!(compact_via_count, eccdb_compact_via_count, u64);
    count!(compact_patch_count, eccdb_compact_patch_count, u64);

    pub fn die_bounds(&self) -> Result<Rect> {
        // SAFETY: The handle and writable output slot are live.
        output(|out| unsafe { sys::eccdb_die_bounds(self.raw, out) }).map(Rect::from)
    }

    pub fn core_bounds(&self) -> Result<Rect> {
        // SAFETY: The handle and writable output slot are live.
        output(|out| unsafe { sys::eccdb_core_bounds(self.raw, out) }).map(Rect::from)
    }

    pub fn row_at(&self, index: u32) -> Result<RowInfo> {
        // SAFETY: The handle and writable output slot are live.
        let row = output(|out| unsafe { sys::eccdb_row_at(self.raw, index, out) })?;
        // SAFETY: Both strings are copied before another call on self.
        let (name, site_name) = unsafe { (copy_string(row.name)?, copy_string(row.site_name)?) };
        Ok(RowInfo {
            name,
            site_name,
            origin: row.origin.into(),
            bounds: row.bounds.into(),
            orient: Orient::from_raw(row.orient),
        })
    }

    pub fn find_instance(&self, name: &str) -> Result<InstanceId> {
        let name = string_view(name)?;
        // SAFETY: The handle, input string and writable output are live.
        output(|out| unsafe { sys::eccdb_find_instance(self.raw, name, out) }).map(InstanceId)
    }

    pub fn get_instance(&self, id: InstanceId) -> Result<InstanceInfo> {
        // SAFETY: The handle and writable output are live; the ABI validates id.
        let info = output(|out| unsafe { sys::eccdb_get_instance(self.raw, id.0, out) })?;
        Ok(InstanceInfo {
            id: InstanceId(info.id),
            master: MasterId(info.master),
            // SAFETY: The string is copied before another call on self.
            name: unsafe { copy_string(info.name) }?,
            origin: info.origin.into(),
            orient: Orient::from_raw(info.orient),
            status: PlacementStatus::from_raw(info.status),
        })
    }

    pub fn create_instance(&self, name: &str, master: MasterId) -> Result<InstanceId> {
        let name = string_view(name)?;
        // SAFETY: The handle, input string and writable output are live.
        output(|out| unsafe { sys::eccdb_create_instance(self.raw, name, master.0, out) })
            .map(InstanceId)
    }

    pub fn place_instance(
        &self,
        id: InstanceId,
        origin: Point,
        orient: Orient,
        status: PlacementStatus,
    ) -> Result<()> {
        // SAFETY: The handle is live; EccDB validates IDs and placement values.
        check(unsafe {
            sys::eccdb_place_instance(self.raw, id.0, origin.into(), orient.raw(), status.raw())
        })
    }

    pub fn destroy_instance(&self, id: InstanceId) -> Result<()> {
        // SAFETY: The handle is live; EccDB validates id.
        check(unsafe { sys::eccdb_destroy_instance(self.raw, id.0) })
    }

    pub fn find_net(&self, name: &str) -> Result<NetId> {
        let name = string_view(name)?;
        // SAFETY: The handle, input string and writable output are live.
        output(|out| unsafe { sys::eccdb_find_net(self.raw, name, out) }).map(NetId)
    }

    pub fn create_net(&self, name: &str, special: bool) -> Result<NetId> {
        let name = string_view(name)?;
        // SAFETY: The handle, input string and writable output are live.
        output(|out| unsafe { sys::eccdb_create_net(self.raw, name, u8::from(special), out) })
            .map(NetId)
    }

    pub fn destroy_net(&self, id: NetId) -> Result<()> {
        // SAFETY: The handle is live; EccDB validates id.
        check(unsafe { sys::eccdb_destroy_net(self.raw, id.0) })
    }

    pub fn connect_pin(&self, instance: InstanceId, pin: &str, net: NetId) -> Result<()> {
        let pin = string_view(pin)?;
        // SAFETY: The handle and input string are live; EccDB validates the IDs.
        check(unsafe { sys::eccdb_connect_pin(self.raw, instance.0, pin, net.0) })
    }

    pub fn disconnect_pin(&self, instance: InstanceId, pin: &str) -> Result<()> {
        let pin = string_view(pin)?;
        // SAFETY: The handle and input string are live; EccDB validates the ID.
        check(unsafe { sys::eccdb_disconnect_pin(self.raw, instance.0, pin) })
    }
}
