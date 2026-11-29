// SPDX-License-Identifier: MulanPSL-2.0
#![deny(unsafe_op_in_unsafe_fn)]

use std::{
    fs,
    path::{Path, PathBuf},
    sync::atomic::{AtomicI32, Ordering},
};

use eccdb::{
    BinaryCodec, Database, DomainKind, DrcViolation, EccdbError, InstanceId, LayerId, LoadMask,
    Orient, PlacementStatus, Point, Rect,
};
use eccdb_reader::EccdbFile;

fn write_fixture(dir: &Path) -> (PathBuf, PathBuf, PathBuf) {
    let lef = dir.join("fixture.lef");
    let def = dir.join("fixture.def");
    let verilog = dir.join("fixture.v");
    fs::write(
        &lef,
        r#"VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M1
SITE coreSite
  CLASS CORE ;
  SIZE 0.2 BY 0.4 ;
END coreSite
MACRO INV
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 0.2 BY 0.4 ;
  SITE coreSite ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0 0 0.05 0.05 ;
    END
  END A
  PIN Y
    DIRECTION OUTPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.1 0 0.15 0.05 ;
    END
  END Y
END INV
END LIBRARY
"#,
    )
    .unwrap();
    fs::write(
        &def,
        r#"VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN consumer ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
ROW ROW0 coreSite 0 0 N DO 10 BY 1 STEP 200 0 ;
COMPONENTS 1 ;
- u0 INV + PLACED ( 200 200 ) N ;
END COMPONENTS
NETS 1 ;
- n0 ( u0 A ) + ROUTED M1 ( 300 300 ) ( 800 300 ) ;
END NETS
END DESIGN
"#,
    )
    .unwrap();
    fs::write(
        &verilog,
        "module consumer (input a, output y); INV u0 (.A(a), .Y(y)); endmodule\n",
    )
    .unwrap();
    (lef, def, verilog)
}

fn spatial_queries(db: &Database, layer: LayerId, rect: Rect, instance: InstanceId) {
    // Sampling is the first spatial operation on the newly opened database.
    let sample = db.query_layer_sample(layer, rect, 32, 8).unwrap();
    assert!(!sample.is_empty());
    assert_eq!(sample[0].database_cookie(), layer.database_cookie());

    let cancel = AtomicI32::new(0);
    let prefix = db.query_layer_prefix(layer, rect, 8, &cancel, 8).unwrap();
    assert_eq!(prefix.ids, sample);
    cancel.store(1, Ordering::Relaxed);
    assert!(matches!(
        db.query_layer_prefix(layer, rect, 8, &cancel, 8),
        Err(EccdbError::Cancelled(message)) if !message.is_empty()
    ));

    let hits = db.query_layer_shapes(layer, rect, 8).unwrap();
    assert!(!hits.truncated);
    assert!(hits.ids.contains(&sample[0]));
    let no_capacity = db.query_layer_shapes(layer, rect, 0).unwrap();
    assert!(no_capacity.truncated);
    assert!(no_capacity.ids.is_empty());
    assert!(hits
        .ids
        .contains(&db.hit_test_point(Point::new(450, 300), 1).unwrap()));

    let instances = db.query_instances_in_rect(rect, 8).unwrap();
    assert_eq!(instances.ids, [instance]);
    assert!(!instances.truncated);
}

fn compare_binary(db: &Database, path: &Path, final_origin: Point, violation: &DrcViolation) {
    db.write_binary_v3(path, DomainKind::Bundle, BinaryCodec::None)
        .unwrap();
    let expected = db.design_info().unwrap();

    // SAFETY: The file was just written to a private test directory. No writer
    // modifies or truncates it while the mapping is live.
    let file = unsafe { EccdbFile::open(path) }.unwrap();
    file.verify_file_hash().unwrap();
    let global = file.design_global().unwrap();
    let symbols = file.symbols().unwrap();
    assert_eq!(
        symbols.get(global.design_name_sym).unwrap(),
        Some(expected.name.as_str())
    );
    assert_eq!(global.dbu_per_micron, expected.dbu_per_micron);
    assert_eq!(global.instance_count, expected.instance_count);
    assert_eq!(global.net_count, expected.net_count);
    assert_eq!(global.wire_count, expected.wire_count);

    let instances = file.instances().unwrap();
    assert_eq!(instances.records.len(), 1);
    let instance = instances.records.get(0).unwrap();
    assert_eq!(symbols.get(instance.name_sym).unwrap(), Some("u0"));
    assert_eq!(
        (instance.x, instance.y),
        (final_origin.x(), final_origin.y())
    );
    assert_eq!(instance.orient, Orient::FN.raw());
    assert_eq!(instance.status, PlacementStatus::Placed.raw());

    let drc = file.drc().unwrap();
    let record = drc.violations.get(0).unwrap();
    assert_eq!(drc.violations.len(), 1);
    assert_eq!(
        drc.violation_names(record).unwrap(),
        (
            Some(violation.violation_type.as_str()),
            Some(violation.layer.as_str())
        ),
    );
    assert_eq!(
        drc.violation_nets(record).unwrap().as_slice().unwrap(),
        violation.net_indices
    );
    assert_eq!(record.required_size, violation.required_size);

    let native = Database::open_binary_v3(path, LoadMask::Full, None, None).unwrap();
    assert_eq!(native.design_info().unwrap(), expected);
    let id = native.find_instance("u0").unwrap();
    assert_eq!(native.get_instance(id).unwrap().origin, final_origin);
    let partial = Database::open_binary_v3(path, LoadMask::NetlistOnly, None, None).unwrap();
    assert_eq!(partial.design_info().unwrap(), expected);
    assert!(partial.find_instance("u0").is_ok());
}

#[test]
fn read_write_end_to_end() {
    let dir = tempfile::tempdir_in(env!("CARGO_TARGET_TMPDIR")).unwrap();
    let (lef, def, verilog) = write_fixture(dir.path());
    let mut db = Database::open_lef_def(&[&lef], &def).unwrap();
    let logical = Database::open_lef_verilog(&[&lef], &verilog, Some("consumer")).unwrap();
    assert_eq!(logical.instance_count().unwrap(), 1);

    let design = db.design_info().unwrap();
    assert_eq!(design.name, "consumer");
    assert_eq!(design.dbu_per_micron, 1000);
    assert_eq!(db.row_count().unwrap(), 1);
    assert_eq!(db.row_at(0).unwrap().site_name, "coreSite");
    assert_eq!(db.lib_site_at(0).unwrap().width, 200);
    assert_eq!(db.compact_segment_count().unwrap(), 1);
    let layer = db.tech_layer_by_name("M1").unwrap();
    assert_eq!(db.tech_layer_count().unwrap(), 1);
    assert_eq!(db.tech_layer_at(0).unwrap().id, layer.id);
    assert_eq!(layer.width, 100);
    let master = db.lib_cell_master_by_name("INV").unwrap();
    assert_eq!(db.lib_cell_master_at(0).unwrap().id, master.id);
    assert_eq!(db.lib_master_term_count(master.id).unwrap(), 2);
    assert_eq!(db.lib_master_term_at(master.id, 0).unwrap().port_count, 1);

    let instance = db.find_instance("u0").unwrap();
    let rect = db.die_bounds().unwrap();
    assert_eq!(rect, Rect::new(0, 0, 2000, 2000));
    spatial_queries(&db, layer.id, rect, instance);
    let geometry = db.export_geometry_payload_batch(layer.id, rect).unwrap();
    assert!(!geometry.headers().is_empty());
    assert!(!geometry.segments().is_empty());
    let overview = db.export_overview_batch(0, layer.id, rect).unwrap();
    assert!(!overview.tiles().is_empty());

    let initial = db.get_instance(instance).unwrap().origin;
    {
        let tx = db.transaction().unwrap();
        let id = tx.create_instance("u1", master.id).unwrap();
        tx.place_instance(id, Point::new(600, 200), Orient::N, PlacementStatus::Placed)
            .unwrap();
        let net = tx.create_net("n1", false).unwrap();
        tx.connect_pin(id, "A", net).unwrap();
        tx.commit().unwrap();
    }
    assert_eq!(db.instance_count().unwrap(), 2);
    assert_eq!(db.net_count().unwrap(), 2);
    let added = db.find_instance("u1").unwrap();
    {
        let tx = db.transaction().unwrap();
        tx.destroy_instance(added).unwrap();
        tx.place_instance(
            instance,
            Point::new(400, 400),
            Orient::S,
            PlacementStatus::Fixed,
        )
        .unwrap();
        assert!(matches!(
            tx.find_instance("u1"),
            Err(EccdbError::NotFound(_))
        ));
    }
    assert_eq!(db.find_instance("u1").unwrap(), added);
    assert_eq!(db.get_instance(instance).unwrap().origin, initial);
    db.disconnect_pin(added, "A").unwrap();
    db.destroy_net(db.find_net("n1").unwrap()).unwrap();
    db.destroy_instance(added).unwrap();
    assert!(matches!(db.find_net("n1"), Err(EccdbError::NotFound(_))));

    let placements = db.export_placement_batch().unwrap();
    let columns = placements.columns();
    assert_eq!(columns.instance_id(0), Some(instance));
    assert_eq!(columns.instance_ids(), [instance.raw()]);
    assert_eq!(columns.x(), [initial.x()]);
    assert_eq!(columns.width(), [200]);
    let snapshot_x = columns.x().as_ptr();
    assert_eq!(snapshot_x, placements.columns().x().as_ptr());
    assert!(matches!(
        db.apply_placement_batch(&placements, &[], &[500], None),
        Err(EccdbError::InvalidArgument(_))
    ));
    assert!(matches!(
        logical.apply_placement_batch(&placements, &[390], &[500], None),
        Err(EccdbError::InvalidDbHandle(_))
    ));
    db.apply_placement_batch(&placements, &[390], &[500], Some(&[Orient::FN]))
        .unwrap();
    assert_eq!(columns.x(), [initial.x()]);
    assert_eq!(
        db.get_instance(instance).unwrap().origin,
        Point::new(390, 500)
    );

    let instance_view = db.export_instance_view_batch().unwrap();
    assert_eq!(instance_view.name(0), Some(b"u0".as_slice()));
    assert_eq!(instance_view.name(1), None);
    assert_eq!(instance_view.master_ids(), [master.id.raw()]);
    assert_eq!(instance_view.placement().x(), [390]);
    db.prepare_read_views().unwrap();

    assert!(matches!(
        db.edit_session(columns.revision()),
        Err(EccdbError::Conflict(_))
    ));
    let before = db.get_instance(instance).unwrap().origin;
    let mut stale_edit = db.edit_session(db.revision()).unwrap();
    stale_edit.move_instance(instance, 10, 20).unwrap();
    let intervening = db.create_net("intervening", false).unwrap();
    assert!(matches!(stale_edit.commit(), Err(EccdbError::Conflict(_))));
    db.destroy_net(intervening).unwrap();
    {
        let mut abandoned = db.edit_session(db.revision()).unwrap();
        abandoned.move_instance(instance, 100, 100).unwrap();
    }
    assert_eq!(db.get_instance(instance).unwrap().origin, before);

    let mut edit = db.edit_session(db.revision()).unwrap();
    edit.move_instance(instance, 10, -20).unwrap();
    edit.move_instance(instance, 5, 2).unwrap();
    let deltas = edit.commit().unwrap();
    let [delta] = deltas.as_slice() else {
        panic!("expected one delta")
    };
    let final_origin = Point::new(405, 482);
    assert_eq!(delta.instance(), instance);
    assert_eq!(delta.before(), before);
    assert_eq!(delta.after(), final_origin);
    assert_eq!(db.get_instance(instance).unwrap().origin, final_origin);

    let violation = DrcViolation {
        bounds: Rect::new(1, 2, 3, 4),
        violation_type: "spacing".into(),
        layer: "M1".into(),
        net_indices: vec![-1],
        required_size: 42,
        is_routing: true,
    };
    let drc = db.drc_pack();
    drc.add_violation(&violation).unwrap();
    assert_eq!(drc.count().unwrap(), 1);
    assert_eq!(drc.get(0).unwrap(), violation);
    let clocks = db.clock_tree_pack();
    assert_eq!(clocks.summary().unwrap().clock_count, 0);
    clocks.clear().unwrap();

    compare_binary(
        &db,
        &dir.path().join("snapshot.v3"),
        final_origin,
        &violation,
    );
    drc.clear().unwrap();
    assert_eq!(drc.count().unwrap(), 0);

    let output = |name: &str| dir.path().join(name);
    db.write_def(output("output.def")).unwrap();
    db.write_verilog(output("output.v")).unwrap();
    db.write_gds(output("output.gds")).unwrap();
    db.write_abstract_lef(output("output.lef")).unwrap();
    db.write_macro_tcl(output("output.tcl")).unwrap();
    db.render_thumbnail_png(output("output.png"), 64, 48)
        .unwrap();

    assert!(fs::read_to_string(output("output.def"))
        .unwrap()
        .contains("u0"));
    assert!(fs::read_to_string(output("output.v"))
        .unwrap()
        .contains("module consumer"));
    assert!(fs::metadata(output("output.gds")).unwrap().len() > 0);
    assert!(fs::metadata(output("output.lef")).unwrap().len() > 0);
    assert!(output("output.tcl").is_file());
    let png = fs::read(output("output.png")).unwrap();
    assert_eq!(&png[..8], b"\x89PNG\r\n\x1a\n");
    assert_eq!(&png[16..24], [0, 0, 0, 64, 0, 0, 0, 48]);

    drop(db);
    assert_eq!(deltas.as_slice()[0].after(), final_origin);
    assert_eq!(placements.columns().x(), [initial.x()]);
    assert_eq!(instance_view.name(0), Some(b"u0".as_slice()));
    assert!(!geometry.headers().is_empty());
    assert!(!overview.tiles().is_empty());
}

#[test]
fn empty_batches_and_edit() {
    let db = Database::create_empty().unwrap();
    let placements = db.export_placement_batch().unwrap();
    assert!(placements.columns().x().is_empty());
    db.apply_placement_batch(&placements, &[], &[], None)
        .unwrap();
    let instances = db.export_instance_view_batch().unwrap();
    assert_eq!(instances.name_offsets(), [0]);
    assert!(instances.name_bytes().is_empty());
    let deltas = db.edit_session(db.revision()).unwrap().commit().unwrap();
    assert!(deltas.as_slice().is_empty());
}
