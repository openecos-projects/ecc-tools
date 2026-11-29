// SPDX-License-Identifier: MulanPSL-2.0

use std::{ptr, slice};

use eccdb_sys as sys;

use crate::{
    error::{check, output},
    Database, EccdbError, InstanceId, LayerId, Orient, Point, Rect, Result,
};

pub use sys::{
    eccdb_geom_header_t as GeometryHeader, eccdb_geom_point_t as GeometryPoint,
    eccdb_geom_polygon_t as GeometryPolygon, eccdb_geom_rectangle_t as GeometryRectangle,
    eccdb_geom_segment_t as GeometrySegment, eccdb_geom_via_t as GeometryVia,
    eccdb_overview_tile_t as OverviewTile,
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
batch_owner!(
    GeometryPayloadBatch,
    eccdb_geom_payload_batch_t,
    eccdb_geom_payload_view_t,
    eccdb_geom_payload_batch_release
);
batch_owner!(
    OverviewBatch,
    eccdb_overview_batch_t,
    eccdb_overview_view_t,
    eccdb_overview_batch_release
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

macro_rules! geometry_plane {
    ($name:ident, $count:ident, $ty:ty) => {
        pub fn $name(&self) -> &[$ty] {
            // SAFETY: The batch owns the initialized plane for its declared length.
            unsafe { owned_slice(self, self.view.$name, self.view.$count as usize) }
        }
    };
}

impl GeometryPayloadBatch {
    geometry_plane!(headers, header_count, GeometryHeader);
    geometry_plane!(segments, segment_count, GeometrySegment);
    geometry_plane!(rectangles, rectangle_count, GeometryRectangle);
    geometry_plane!(polygons, polygon_count, GeometryPolygon);
    geometry_plane!(points, point_count, GeometryPoint);
    geometry_plane!(vias, via_count, GeometryVia);

    pub fn polygon_points(&self) -> &[Point] {
        // SAFETY: Point is transparent over the C point type and the batch owns the plane.
        unsafe {
            owned_slice(
                self,
                self.view.polygon_points.cast(),
                self.view.polygon_point_count as usize,
            )
        }
    }

    pub fn geometry_epoch(&self) -> u64 {
        self.view.geometry_epoch
    }
}

impl OverviewBatch {
    pub fn tiles(&self) -> &[OverviewTile] {
        // SAFETY: The batch owns count initialized tiles.
        unsafe { owned_slice(self, self.view.tiles, self.view.count as usize) }
    }

    pub fn lod(&self) -> u8 {
        self.view.lod
    }

    pub fn base_tile_size(&self) -> i64 {
        self.view.base_tile_size
    }

    pub fn geometry_epoch(&self) -> u64 {
        self.view.geometry_epoch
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

    pub fn export_geometry_payload_batch(
        &self,
        layer: LayerId,
        rect: Rect,
    ) -> Result<GeometryPayloadBatch> {
        let mut view = Default::default();
        // SAFETY: The database handle and writable output slots are live.
        let handle = output(|out| unsafe {
            sys::eccdb_export_geom_payload_batch(self.raw, layer.0, rect.into(), out, &mut view)
        })?;
        Ok(GeometryPayloadBatch { handle, view })
    }

    pub fn export_overview_batch(
        &self,
        lod: u8,
        layer: LayerId,
        rect: Rect,
    ) -> Result<OverviewBatch> {
        let mut view = Default::default();
        // SAFETY: The database handle and writable output slots are live.
        let handle = output(|out| unsafe {
            sys::eccdb_export_overview_batch(self.raw, lod, layer.0, rect.into(), out, &mut view)
        })?;
        Ok(OverviewBatch { handle, view })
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
