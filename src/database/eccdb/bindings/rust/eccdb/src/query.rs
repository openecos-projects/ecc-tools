// SPDX-License-Identifier: MulanPSL-2.0

use std::sync::atomic::AtomicI32;

use eccdb_sys as sys;

use crate::{
    error::{check, output},
    Database, InstanceId, LayerId, Point, Rect, Result, ShapeId,
};

/// Results in the order returned by the spatial index.
#[derive(Debug)]
pub struct QueryHits<T> {
    pub ids: Vec<T>,
    pub truncated: bool,
}

fn query<T: Default + Clone, I>(
    capacity: u32,
    wrap: impl FnMut(T) -> I,
    call: impl FnOnce(*mut T, *mut u32, *mut u8) -> sys::eccdb_status_t,
) -> Result<QueryHits<I>> {
    let mut rows = vec![T::default(); capacity as usize];
    let mut written = 0;
    let mut truncated = 0;
    check(call(rows.as_mut_ptr(), &mut written, &mut truncated))?;
    rows.truncate(written as usize);
    Ok(QueryHits {
        ids: rows.into_iter().map(wrap).collect(),
        truncated: truncated != 0,
    })
}

impl Database {
    pub fn query_layer_shapes(
        &self,
        layer: LayerId,
        rect: Rect,
        capacity: u32,
    ) -> Result<QueryHits<ShapeId>> {
        query(capacity, ShapeId, |ids, count, truncated| {
            // SAFETY: The handle and outputs are live; ids has capacity entries.
            unsafe {
                sys::eccdb_query_layer_shapes(
                    self.raw,
                    layer.0,
                    rect.into(),
                    capacity,
                    ids,
                    count,
                    truncated,
                )
            }
        })
    }

    /// Examines at most max_candidates directory entries without warming the spatial tree.
    pub fn query_layer_sample(
        &self,
        layer: LayerId,
        rect: Rect,
        max_candidates: u32,
        capacity: u32,
    ) -> Result<Vec<ShapeId>> {
        let capacity = capacity.min(max_candidates);
        let hits = query(capacity, ShapeId, |ids, count, _| {
            // SAFETY: The handle and outputs are live; ids has capacity entries.
            unsafe {
                sys::eccdb_query_layer_sample(
                    self.raw,
                    layer.0,
                    rect.into(),
                    max_candidates,
                    capacity,
                    ids,
                    count,
                )
            }
        })?;
        Ok(hits.ids)
    }

    /// Stops after budget hits or when cancel is set to a nonzero value.
    pub fn query_layer_prefix(
        &self,
        layer: LayerId,
        rect: Rect,
        budget: u32,
        cancel: &AtomicI32,
        capacity: u32,
    ) -> Result<QueryHits<ShapeId>> {
        let capacity = capacity.min(budget);
        query(capacity, ShapeId, |ids, count, truncated| {
            // SAFETY: The handle and outputs are live; ids has capacity entries.
            // AtomicI32 supplies aligned i32 storage and the C ABI reads it
            // only through aligned, relaxed 32-bit atomic loads.
            unsafe {
                sys::eccdb_query_layer_prefix(
                    self.raw,
                    layer.0,
                    rect.into(),
                    budget,
                    cancel.as_ptr().cast(),
                    capacity,
                    ids,
                    count,
                    truncated,
                )
            }
        })
    }

    pub fn query_instances_in_rect(
        &self,
        rect: Rect,
        capacity: u32,
    ) -> Result<QueryHits<InstanceId>> {
        query(capacity, InstanceId, |ids, count, truncated| {
            // SAFETY: The handle and outputs are live; ids has capacity entries.
            unsafe {
                sys::eccdb_query_instances_in_rect(
                    self.raw,
                    rect.into(),
                    capacity,
                    ids,
                    count,
                    truncated,
                )
            }
        })
    }

    pub fn hit_test_point(&self, point: Point, radius: i32) -> Result<ShapeId> {
        // SAFETY: The handle and writable output slot are live.
        output(|out| unsafe { sys::eccdb_hit_test_point(self.raw, point.into(), radius, out) })
            .map(ShapeId)
    }
}
