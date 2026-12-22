// SPDX-License-Identifier: MulanPSL-2.0


use eccdb_sys as sys;

use crate::{
    error::check,
    Database, InstanceId, Rect, Result,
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
}
