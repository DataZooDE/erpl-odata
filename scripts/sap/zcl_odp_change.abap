* Changes of the ODP fixture (scripts/sap/odp_fixture.py): one row updated, one inserted, one deleted, in one commit.
* Run ZCL_ODP_DATA first; it prints the state of the table afterwards, to compare what a reader made of the delta with.
CLASS zcl_odp_change DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_odp_change IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    DATA ls_new TYPE zjr_odp_data.
    DATA lv_sum TYPE i.

    UPDATE zjr_odp_data SET item_name = 'Changed', item_value = 5000 WHERE item_id = 'ITEM000001'.
    ls_new = VALUE #( client = sy-mandt item_id = 'NEW0000001' item_name = 'New' item_value = 7000
                      changed_at = '20260102000000.0000000' ).
    INSERT zjr_odp_data FROM @ls_new.
    DELETE FROM zjr_odp_data WHERE item_id = 'ITEM000002'.
    COMMIT WORK AND WAIT.

    SELECT COUNT(*) AS cnt, SUM( item_value ) AS total FROM zjr_odp_data INTO @DATA(ls_now).
    lv_sum = ls_now-total.
    out->write( |rows={ ls_now-cnt } sum={ lv_sum }| ).
  ENDMETHOD.
ENDCLASS.
