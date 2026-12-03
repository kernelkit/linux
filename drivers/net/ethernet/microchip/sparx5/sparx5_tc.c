// SPDX-License-Identifier: GPL-2.0+
/* Microchip Sparx5 Switch driver
 *
 * Copyright (c) 2022 Microchip Technology Inc. and its subsidiaries.
 */

#include <net/pkt_cls.h>
#include <net/pkt_sched.h>

#include "sparx5_tc.h"
#include "sparx5_main.h"
#include "sparx5_qos.h"

/* tc block handling */
static LIST_HEAD(sparx5_block_cb_list);

static int sparx5_tc_block_cb(enum tc_setup_type type,
			      void *type_data,
			      void *cb_priv, bool ingress)
{
	struct net_device *ndev = cb_priv;

	switch (type) {
	case TC_SETUP_CLSMATCHALL:
		return sparx5_tc_matchall(ndev, type_data, ingress);
	case TC_SETUP_CLSFLOWER:
		return sparx5_tc_flower(ndev, type_data, ingress);
	default:
		return -EOPNOTSUPP;
	}
}

static int sparx5_tc_block_cb_ingress(enum tc_setup_type type,
				      void *type_data,
				      void *cb_priv)
{
	return sparx5_tc_block_cb(type, type_data, cb_priv, true);
}

static int sparx5_tc_block_cb_egress(enum tc_setup_type type,
				     void *type_data,
				     void *cb_priv)
{
	return sparx5_tc_block_cb(type, type_data, cb_priv, false);
}

static int sparx5_tc_setup_block(struct net_device *ndev,
				 struct flow_block_offload *fbo)
{
	flow_setup_cb_t *cb;

	if (fbo->binder_type == FLOW_BLOCK_BINDER_TYPE_CLSACT_INGRESS)
		cb = sparx5_tc_block_cb_ingress;
	else if (fbo->binder_type == FLOW_BLOCK_BINDER_TYPE_CLSACT_EGRESS)
		cb = sparx5_tc_block_cb_egress;
	else
		return -EOPNOTSUPP;

	return flow_block_cb_setup_simple(fbo, &sparx5_block_cb_list,
					  cb, ndev, ndev, false);
}

static void sparx5_tc_get_layer_and_idx(struct sparx5 *sparx5, u32 parent,
					u32 portno, u32 *layer, u32 *idx)
{
	if (parent == TC_H_ROOT) {
		*layer = 2;
		*idx = portno;
	} else {
		u32 queue = TC_H_MIN(parent) - 1;
		*layer = 0;
		*idx = sparx5_hsch_l0_get_idx(sparx5, portno, queue);
	}
}

static int sparx5_tc_setup_qdisc_mqprio(struct net_device *ndev,
					struct tc_mqprio_qopt_offload *m)
{
	m->qopt.hw = TC_MQPRIO_HW_OFFLOAD_TCS;

	if (m->qopt.num_tc == 0)
		return sparx5_tc_mqprio_del(ndev);
	else
		return sparx5_tc_mqprio_add(ndev, &m->qopt);
}

static int sparx5_tc_setup_qdisc_tbf(struct net_device *ndev,
				     struct tc_tbf_qopt_offload *qopt)
{
	struct sparx5_port *port = netdev_priv(ndev);
	bool root = qopt->parent == TC_H_ROOT;
	u32 layer, se_idx;
	int err;

	sparx5_tc_get_layer_and_idx(port->sparx5, qopt->parent, port->portno,
				    &layer, &se_idx);

	switch (qopt->command) {
	case TC_TBF_REPLACE:
		err = sparx5_tc_tbf_add(port, &qopt->replace_params, layer,
					se_idx);
		if (!err && root)
			port->tbf_handle = qopt->handle;
		return err;
	case TC_TBF_DESTROY:
		if (root)
			port->tbf_handle = 0;
		return sparx5_tc_tbf_del(port, layer, se_idx);
	case TC_TBF_STATS:
		return sparx5_tc_tbf_stats(port, layer, se_idx);
	case TC_TBF_GRAFT:
		/* The child brings its own offload */
		return root && port->tbf_handle ? 0 : -EOPNOTSUPP;
	default:
		return -EOPNOTSUPP;
	}

	return -EOPNOTSUPP;
}

static int sparx5_tc_setup_qdisc_ets(struct net_device *ndev,
				     struct tc_ets_qopt_offload *qopt)
{
	struct tc_ets_qopt_offload_replace_params *params =
		&qopt->replace_params;
	struct sparx5_port *port = netdev_priv(ndev);
	int i, err;

	switch (qopt->command) {
	case TC_ETS_REPLACE:
		/* The root of the port, or under its tbf */
		if (qopt->parent != TC_H_ROOT &&
		    TC_H_MAJ(qopt->parent) != port->tbf_handle)
			return -EOPNOTSUPP;

		/* We support eight priorities */
		if (params->bands != SPX5_PRIOS)
			return -EOPNOTSUPP;

		/* Sanity checks */
		for (i = 0; i < SPX5_PRIOS; ++i) {
			/* Band 0 is served first by tc, queue 7 by the fabric.
			 * The traffic class of a priority is the ETS object's.
			 */
			if (params->priomap[i] != SPX5_PRIOS - 1 - i) {
				netdev_err(ndev, "ets must keep one band per priority, highest first; set the traffic class of a priority with dcb ets\n");
				return -EOPNOTSUPP;
			}

			/* Throw an error if we receive zero weights by tc */
			if (params->quanta[i] && params->weights[i] == 0) {
				pr_err("Invalid ets configuration; band %d has weight zero",
				       i);
				return -EINVAL;
			}
		}

		err = sparx5_tc_ets_add(port, params);
		if (!err)
			port->ets_handle = qopt->handle;
		return err;
	case TC_ETS_DESTROY:
		/* By its handle, a tbf above it is destroyed first */
		if (qopt->handle != port->ets_handle)
			return -EOPNOTSUPP;
		port->ets_handle = 0;
		return sparx5_tc_ets_del(port);
	case TC_ETS_STATS:
		/* Nothing to report, but this is what marks it offloaded */
		return qopt->handle == port->ets_handle ? 0 : -EOPNOTSUPP;
	case TC_ETS_GRAFT:
		return -EOPNOTSUPP;

	default:
		return -EOPNOTSUPP;
	}

	return -EOPNOTSUPP;
}

static int sparx5_tc_setup_qdisc_cbs(struct net_device *ndev,
				     struct tc_cbs_qopt_offload *qopt)
{
	struct sparx5_port *port = netdev_priv(ndev);
	u32 idx;

	idx = sparx5_hsch_l0_get_idx(port->sparx5, port->portno, qopt->queue);

	return qopt->enable ? sparx5_tc_cbs_add(port, qopt, idx) :
			      sparx5_tc_cbs_del(port, idx);
}

static int sparx5_tc_setup_qdisc_taprio(struct net_device *ndev,
					struct tc_taprio_qopt_offload *qopt)
{
	struct sparx5_port *port = netdev_priv(ndev);

	switch (qopt->cmd) {
	case TAPRIO_CMD_REPLACE:
		return sparx5_tc_taprio_add(port, qopt);
	case TAPRIO_CMD_DESTROY:
		return sparx5_tc_taprio_del(port);
	default:
		return -EOPNOTSUPP;
	}
}

/* Only LAN969x can drop the frames over a class's queueMaxSDU */
static int sparx5_tc_query_caps(struct net_device *ndev,
				struct tc_query_caps_base *base)
{
	struct sparx5_port *port = netdev_priv(ndev);
	struct tc_taprio_caps *caps = base->caps;

	if (base->type != TC_SETUP_QDISC_TAPRIO)
		return -EOPNOTSUPP;

	caps->supports_queue_max_sdu = !is_sparx5(port->sparx5);

	return 0;
}

int sparx5_port_setup_tc(struct net_device *ndev, enum tc_setup_type type,
			 void *type_data)
{
	switch (type) {
	case TC_QUERY_CAPS:
		return sparx5_tc_query_caps(ndev, type_data);
	case TC_SETUP_BLOCK:
		return sparx5_tc_setup_block(ndev, type_data);
	case TC_SETUP_QDISC_MQPRIO:
		return sparx5_tc_setup_qdisc_mqprio(ndev, type_data);
	case TC_SETUP_QDISC_TBF:
		return sparx5_tc_setup_qdisc_tbf(ndev, type_data);
	case TC_SETUP_QDISC_ETS:
		return sparx5_tc_setup_qdisc_ets(ndev, type_data);
	case TC_SETUP_QDISC_CBS:
		return sparx5_tc_setup_qdisc_cbs(ndev, type_data);
	case TC_SETUP_QDISC_TAPRIO:
		return sparx5_tc_setup_qdisc_taprio(ndev, type_data);
	default:
		return -EOPNOTSUPP;
	}

	return 0;
}
