* Test data of the ODP fixture (scripts/sap/odp_fixture.py): puts ZJR_ODP_DATA back to its 250 rows.
* Only rows that differ are written: SAP records every write for the ODP queues, also of a row with the same content.
CLASS zcl_odp_data DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
ENDCLASS.

CLASS zcl_odp_data IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    DATA lt_rows TYPE STANDARD TABLE OF zjr_odp_data.
    DATA lt_now  TYPE STANDARD TABLE OF zjr_odp_data.
    DATA lv_sum  TYPE i.
    DATA lv_changed TYPE i.

    DO 250 TIMES.
      APPEND VALUE #( client     = sy-mandt
                      item_id    = |ITEM{ sy-index WIDTH = 6 ALIGN = RIGHT PAD = '0' }|
                      item_name  = |Item { sy-index }|
                      item_value = sy-index
                      changed_at = '20260101000000.0000000' ) TO lt_rows.
    ENDDO.
    SELECT * FROM zjr_odp_data INTO TABLE @lt_now.
    LOOP AT lt_rows INTO DATA(ls_row).
      READ TABLE lt_now INTO DATA(ls_now_row) WITH KEY item_id = ls_row-item_id.
      IF sy-subrc <> 0 OR ls_now_row <> ls_row.
        MODIFY zjr_odp_data FROM @ls_row.
        lv_changed = lv_changed + 1.
      ENDIF.
    ENDLOOP.
    LOOP AT lt_now INTO ls_now_row.
      READ TABLE lt_rows TRANSPORTING NO FIELDS WITH KEY item_id = ls_now_row-item_id.
      IF sy-subrc <> 0.
        DELETE zjr_odp_data FROM @ls_now_row.
        lv_changed = lv_changed + 1.
      ENDIF.
    ENDLOOP.
    COMMIT WORK AND WAIT.

    SELECT COUNT(*) AS cnt, SUM( item_value ) AS total FROM zjr_odp_data INTO @DATA(ls_now).
    lv_sum = ls_now-total.
    out->write( |rows={ ls_now-cnt } sum={ lv_sum } changed={ lv_changed }| ).
  ENDMETHOD.
ENDCLASS.
