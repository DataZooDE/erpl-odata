* Provision the ODP OData services of the fixture (scripts/sap/odp_fixture.py), without the SEGW dialog.
*
* SAP ships no non-UI entry point for this: CL_RSODP_ODATA_GENERATOR only generates the
* MPC/DPC classes, and everything around it (model, service registration, hub activation)
* lives in CL_RSODP_ODATA_ODP_OUT_GA, which is driven by the SEGW guided-activity UI.
* This class performs the same three steps directly:
*
*   1. CL_RSODP_ODATA_GENERATOR->GENERATE_CLASSES      - generate MPC/DPC
*   2. /IWBEP/IF_REGISTER_MDL_SERVICE->REGISTER_SERVICE - register model + service (backend)
*   3. /IWFND/CL_MGW_ACTIVATION_API->ACTIVATE_SERVICE   - add to the Gateway hub + ICF node
*
* It can run again: "already exists" of steps 2 and 3 is printed and passed over. Whether a service works is not decided
* here but by odp_fixture.py, which reads its $metadata.
*
* The ODP name is derived from the CDS view's SQL VIEW name (not the CDS name) plus a category suffix: $F for
* @Analytics.dataCategory #CUBE, $P for #DIMENSION, $T for #TEXT. Query the available ones with
*   SELECT viewname, odpname FROM rsodpabapcdsextb( p_langu = @sy-langu ).
*
* $TMP is deliberate: the extraction annotations and the classic ODP APIs are not released
* for ABAP Cloud, so a HOME-tier package rejects them on an ABAP Cloud developer trial.

CLASS zcl_odp_provision DEFINITION PUBLIC FINAL CREATE PUBLIC.
  PUBLIC SECTION.
    INTERFACES if_oo_adt_classrun.
  PRIVATE SECTION.
    "! iv_id: FCT gives the service Z_ODP_FCT_SRV, its model and its classes
    METHODS provision IMPORTING iv_id  TYPE string
                                io_out TYPE REF TO if_oo_adt_classrun_out.
ENDCLASS.

CLASS zcl_odp_provision IMPLEMENTATION.
  METHOD if_oo_adt_classrun~main.
    " two services over one view: each has a queue of its own, so the read test and the delta test do not meet
    provision( iv_id = 'FCT' io_out = out ).
    provision( iv_id = 'DL2' io_out = out ).
  ENDMETHOD.

  METHOD provision.
    DATA lv_model   TYPE /iwbep/med_mdl_technical_name.
    DATA lv_service TYPE /iwbep/med_grp_technical_name.
    DATA lv_extern  TYPE /iwbep/med_grp_external_name.
    DATA lv_mpc     TYPE seoclsname.
    DATA lv_dpc     TYPE seoclsname.
    DATA lt_odp     TYPE cl_rsodp_odata_odp_out_mpc=>tt_odp.
    DATA ls_odp     TYPE cl_rsodp_odata_odp_out_mpc=>ts_odp.
    DATA lv_rc      TYPE sysubrc.
    DATA lx         TYPE REF TO cx_root.

    lv_model   = |Z_ODP_{ iv_id }_MDL|.
    lv_service = |Z_ODP_{ iv_id }_SRV|.
    lv_extern  = lv_service.
    lv_mpc     = |ZCL_Z_ODP_{ iv_id }_MPC|.
    lv_dpc     = |ZCL_Z_ODP_{ iv_id }_DPC|.
    ls_odp-odpname = 'ZJRODPVSQL$F'.
    APPEND ls_odp TO lt_odp.

    NEW cl_rsodp_odata_generator( )->generate_classes(
      EXPORTING
        i_corrnr          = ''
        i_devclass        = '$TMP'
        i_model_name      = lv_model
        i_model_version   = '0001'
        i_service_name    = lv_service
        i_service_version = '0001'
        i_mpc_name        = lv_mpc
        i_dpc_name        = lv_dpc
        i_context         = 'ABAP_CDS'
        i_t_odp           = lt_odp
      IMPORTING
        e_rc              = lv_rc ).
    io_out->write( |{ lv_service }: generate_classes rc={ lv_rc }| ).
    IF lv_rc <> 0.
      RETURN.
    ENDIF.

    DATA lv_transport TYPE trkorr.
    DATA lv_package   TYPE devclass VALUE '$TMP'.
    TRY.
        CAST /iwbep/if_register_mdl_service( NEW /iwbep/cl_register_mdl_service( ) )->register_service(
          EXPORTING
            iv_service_technical_name = lv_service
            iv_service_version        = '0001'
            iv_service_external_name  = lv_extern
            iv_model_technical_name   = lv_model
            iv_model_version          = '0001'
            iv_model_provider_class   = lv_mpc
            iv_data_provider_class    = lv_dpc
            iv_model_description      = 'erpl-odata ODP test'
            iv_service_description    = 'erpl-odata ODP test'
          CHANGING
            cv_transport              = lv_transport
            cv_package                = lv_package ).
        io_out->write( |{ lv_service }: registered| ).
      CATCH cx_root INTO lx.
        io_out->write( |{ lv_service }: register: { lx->get_text( ) }| ).
    ENDTRY.

    DATA lv_srg  TYPE /iwfnd/med_mdl_srg_identifier.
    DATA lv_tech TYPE /iwfnd/med_mdl_srg_name.
    TRY.
        /iwfnd/cl_mgw_activation_api=>get_instance( )->activate_service(
          EXPORTING
            iv_service_name         = lv_service
            iv_service_version      = '0001'
            iv_system_alias         = 'LOCAL'
            iv_package              = '$TMP'
            iv_default_client       = abap_true
            iv_do_activate_icf_node = abap_true
            iv_suppress_dialog      = abap_true
          IMPORTING
            ev_srg_identifier       = lv_srg
            ev_tech_service_name    = lv_tech ).
        io_out->write( |{ lv_service }: active, { lv_srg }| ).
      CATCH cx_root INTO lx.
        WHILE lx IS BOUND.
          io_out->write( |{ lv_service }: activate: { lx->get_text( ) }| ).
          lx = lx->previous.
        ENDWHILE.
    ENDTRY.
  ENDMETHOD.
ENDCLASS.
