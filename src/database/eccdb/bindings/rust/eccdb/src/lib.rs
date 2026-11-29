// SPDX-License-Identifier: MulanPSL-2.0
//! Read/write access to EccDB through its C ABI.
//!
//! Database calls run on the owning thread. Returned metadata owns its strings,
//! and batch snapshots own the storage backing their borrowed slices.
#![deny(unsafe_op_in_unsafe_fn)]

mod batch;
mod db;
mod design;
mod edit;
mod error;
mod id;
mod packs;
mod query;
mod tech_lib;

pub use batch::*;
pub use db::{Database, DesignInfo};
pub use design::{InstanceInfo, RowInfo};
pub use edit::{DeltaEvent, DeltaEvents, EditSession, Transaction};
pub use error::{EccdbError, Result};
pub use id::*;
pub use packs::{ClockTreePack, ClockTreeSummary, DrcPack, DrcViolation};
pub use query::QueryHits;
pub use tech_lib::{CellMasterInfo, MasterTermInfo, SiteInfo, TechLayerInfo, ViaMasterInfo};
