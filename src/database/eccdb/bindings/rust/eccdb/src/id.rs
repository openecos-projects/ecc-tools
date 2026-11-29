// SPDX-License-Identifier: MulanPSL-2.0

use eccdb_sys as sys;

macro_rules! database_id {
    ($name:ident, $raw:ty) => {
        /// An object identifier local to its originating database.
        #[repr(transparent)]
        #[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
        pub struct $name(pub(crate) $raw);

        impl $name {
            pub fn raw(self) -> u64 {
                self.0.raw
            }

            pub fn database_cookie(self) -> u64 {
                self.0.db_cookie
            }
        }
    };
}

database_id!(InstanceId, sys::eccdb_instance_id_t);
database_id!(NetId, sys::eccdb_net_id_t);
database_id!(ShapeId, sys::eccdb_shape_id_t);
database_id!(LayerId, sys::eccdb_layer_id_t);
database_id!(MasterId, sys::eccdb_master_id_t);
database_id!(ViaId, sys::eccdb_via_id_t);

macro_rules! coordinate_value {
    ($name:ident, $raw:ident, $($field:ident),+) => {
        #[repr(transparent)]
        #[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash)]
        pub struct $name(sys::$raw);

        impl $name {
            pub const fn new($($field: i32),+) -> Self {
                Self(sys::$raw { $($field),+ })
            }

            $(pub const fn $field(self) -> i32 {
                self.0.$field
            })+
        }

        impl From<sys::$raw> for $name {
            fn from(raw: sys::$raw) -> Self {
                Self(raw)
            }
        }

        impl From<$name> for sys::$raw {
            fn from(value: $name) -> Self {
                value.0
            }
        }
    };
}

coordinate_value!(Point, eccdb_point_t, x, y);
coordinate_value!(Rect, eccdb_rect_t, ll_x, ll_y, ur_x, ur_y);

macro_rules! abi_value {
    ($name:ident, $raw:ty, $($variant:ident = $value:ident),+ $(,)?) => {
        #[repr(transparent)]
        #[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
        pub struct $name($raw);

        impl $name {
            $(
                #[allow(non_upper_case_globals)]
                pub const $variant: Self = Self(sys::$value as $raw);
            )+

            pub fn raw(self) -> $raw {
                self.0
            }
        }
    };
}

abi_value!(
    Orient,
    u8,
    N = ECCDB_ORIENT_N,
    S = ECCDB_ORIENT_S,
    E = ECCDB_ORIENT_E,
    W = ECCDB_ORIENT_W,
    FN = ECCDB_ORIENT_FN,
    FS = ECCDB_ORIENT_FS,
    FE = ECCDB_ORIENT_FE,
    FW = ECCDB_ORIENT_FW
);
abi_value!(
    PlacementStatus,
    u8,
    Unplaced = ECCDB_UNPLACED,
    Placed = ECCDB_PLACED,
    Fixed = ECCDB_FIXED,
    Cover = ECCDB_COVER
);
abi_value!(
    LoadMask,
    u32,
    GlobalOnly = ECCDB_LOAD_GLOBAL_ONLY,
    NetlistOnly = ECCDB_LOAD_NETLIST_ONLY,
    ViewerFirstFrame = ECCDB_LOAD_VIEWER_FIRST_FRAME,
    Full = ECCDB_LOAD_FULL
);
abi_value!(
    BinaryCodec,
    u8,
    None = ECCDB_CODEC_NONE,
    Zstd = ECCDB_CODEC_ZSTD,
    Zlib = ECCDB_CODEC_ZLIB
);
abi_value!(
    DomainKind,
    u16,
    Tech = ECCDB_DOMAIN_TECH,
    Library = ECCDB_DOMAIN_LIBRARY,
    Design = ECCDB_DOMAIN_DESIGN,
    Bundle = ECCDB_DOMAIN_BUNDLE
);

impl Orient {
    pub(crate) fn from_raw(value: sys::eccdb_orient_t) -> Self {
        Self(value)
    }
}

impl PlacementStatus {
    pub(crate) fn from_raw(value: sys::eccdb_placement_status_t) -> Self {
        Self(value)
    }
}
