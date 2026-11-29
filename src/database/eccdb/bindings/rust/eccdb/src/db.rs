// SPDX-License-Identifier: MulanPSL-2.0

use std::{
    ffi::{c_char, CString},
    marker::PhantomData,
    path::Path,
    ptr,
};

use eccdb_sys as sys;

use crate::{
    error::{check, copy_string, count32, output},
    BinaryCodec, DomainKind, EccdbError, LoadMask, Result,
};

/// An owned EccDB database, confined to its originating thread.
///
/// ```compile_fail
/// fn assert_send<T: Send>() {}
/// assert_send::<eccdb::Database>();
/// ```
///
/// ```compile_fail
/// fn assert_sync<T: Sync>() {}
/// assert_sync::<eccdb::Database>();
/// ```
pub struct Database {
    pub(crate) raw: *mut sys::eccdb_db_t,
    thread_bound: PhantomData<*mut ()>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DesignInfo {
    pub name: String,
    pub dbu_per_micron: i32,
    pub instance_count: u64,
    pub net_count: u64,
    pub wire_count: u64,
}

fn c_path(path: &Path) -> Result<CString> {
    CString::new(path.as_os_str().as_encoded_bytes())
        .map_err(|_| EccdbError::InvalidArgument("path contains a NUL byte".into()))
}

fn optional_ptr(value: &Option<CString>) -> *const c_char {
    value.as_ref().map_or(ptr::null(), |s| s.as_ptr())
}

macro_rules! write_file {
    ($name:ident, $ffi:ident) => {
        pub fn $name(&self, path: impl AsRef<Path>) -> Result<()> {
            let path = c_path(path.as_ref())?;
            // SAFETY: The handle and NUL-terminated path are live for the call.
            check(unsafe { sys::$ffi(self.raw, path.as_ptr()) })
        }
    };
}

impl Database {
    fn open(call: impl FnOnce(*mut *mut sys::eccdb_db_t) -> sys::eccdb_status_t) -> Result<Self> {
        let raw = output(call)?;
        Ok(Self {
            raw,
            thread_bound: PhantomData,
        })
    }

    pub fn create_empty() -> Result<Self> {
        // SAFETY: The closure receives a writable handle slot.
        Self::open(|out| unsafe { sys::eccdb_create_empty(out) })
    }

    pub fn open_lef_def(lefs: &[impl AsRef<Path>], def: impl AsRef<Path>) -> Result<Self> {
        let def = c_path(def.as_ref())?;
        Self::open_text(lefs, |count, paths, out| {
            // SAFETY: All path strings and the output slot are live for the call.
            unsafe { sys::eccdb_open_lef_def(count, paths, def.as_ptr(), out) }
        })
    }

    pub fn open_lef_verilog(
        lefs: &[impl AsRef<Path>],
        verilog: impl AsRef<Path>,
        top: Option<&str>,
    ) -> Result<Self> {
        let verilog = c_path(verilog.as_ref())?;
        let top = top
            .map(CString::new)
            .transpose()
            .map_err(|_| EccdbError::InvalidArgument("top name contains a NUL byte".into()))?;
        Self::open_text(lefs, |count, paths, out| {
            // SAFETY: All strings and the output slot are live; top may be null.
            unsafe {
                sys::eccdb_open_lef_verilog(count, paths, verilog.as_ptr(), optional_ptr(&top), out)
            }
        })
    }

    fn open_text(
        lefs: &[impl AsRef<Path>],
        call: impl FnOnce(u32, *const *const c_char, *mut *mut sys::eccdb_db_t) -> sys::eccdb_status_t,
    ) -> Result<Self> {
        let count = count32(lefs.len())?;
        let paths = lefs
            .iter()
            .map(|path| c_path(path.as_ref()))
            .collect::<Result<Vec<_>>>()?;
        let pointers: Vec<_> = paths.iter().map(|path| path.as_ptr()).collect();
        Self::open(|out| call(count, pointers.as_ptr(), out))
    }

    pub fn open_binary_v3(
        path: impl AsRef<Path>,
        mask: LoadMask,
        tech_dep: Option<&Path>,
        lib_dep: Option<&Path>,
    ) -> Result<Self> {
        let path = c_path(path.as_ref())?;
        let tech_dep = tech_dep.map(c_path).transpose()?;
        let lib_dep = lib_dep.map(c_path).transpose()?;
        Self::open(|out| {
            // SAFETY: The path and output slot are live; dependencies may be null.
            unsafe {
                sys::eccdb_open_binary_v3(
                    path.as_ptr(),
                    mask.raw(),
                    optional_ptr(&tech_dep),
                    optional_ptr(&lib_dep),
                    out,
                )
            }
        })
    }

    write_file!(write_def, eccdb_write_def);
    write_file!(write_verilog, eccdb_write_verilog);
    write_file!(write_gds, eccdb_write_gds);
    write_file!(write_abstract_lef, eccdb_write_abstract_lef);
    write_file!(write_macro_tcl, eccdb_write_macro_tcl);

    pub fn write_binary_v3(
        &self,
        path: impl AsRef<Path>,
        domain: DomainKind,
        codec: BinaryCodec,
    ) -> Result<()> {
        let path = c_path(path.as_ref())?;
        // SAFETY: The handle and NUL-terminated path are live for the call.
        check(unsafe {
            sys::eccdb_write_binary_v3(self.raw, path.as_ptr(), domain.raw(), codec.raw())
        })
    }

    pub fn render_thumbnail_png(
        &self,
        path: impl AsRef<Path>,
        width: u32,
        height: u32,
    ) -> Result<()> {
        let path = c_path(path.as_ref())?;
        // SAFETY: The handle and NUL-terminated path are live for the call.
        check(unsafe { sys::eccdb_render_thumbnail_png(self.raw, path.as_ptr(), width, height) })
    }

    pub fn prepare_read_views(&self) -> Result<()> {
        // SAFETY: self owns a live database handle on the calling thread.
        check(unsafe { sys::eccdb_prepare_read_views(self.raw) })
    }

    pub fn revision(&self) -> u64 {
        // SAFETY: self owns a live database handle on the calling thread.
        unsafe { sys::eccdb_revision(self.raw) }
    }

    pub fn design_info(&self) -> Result<DesignInfo> {
        // SAFETY: The handle and writable output are live.
        let info = output(|out| unsafe { sys::eccdb_design_info(self.raw, out) })?;
        Ok(DesignInfo {
            // SAFETY: The string is copied before another call on self.
            name: unsafe { copy_string(info.name) }?,
            dbu_per_micron: info.dbu_per_micron,
            instance_count: info.instance_count,
            net_count: info.net_count,
            wire_count: info.wire_count,
        })
    }
}

impl Drop for Database {
    fn drop(&mut self) {
        // SAFETY: This is the unique owner of the database handle.
        unsafe { sys::eccdb_close(self.raw) };
    }
}
