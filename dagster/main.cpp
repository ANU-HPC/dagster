/*************************
Copyright 2020 Mark Burgess

This file is part of Dagster.

Dagster is free software; you can redistribute it 
and/or modify it under the terms of the GNU General 
Public License as published by the Free Software 
Foundation; either version 2 of the License, or
(at your option) any later version.

Dagster is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the
implied warranty of MERCHANTABILITY or FITNESS FOR 
A PARTICULAR PURPOSE. See the GNU General Public 
License for more details.

You should have received a copy of the GNU General 
Public License along with Dagster.
If not, see <http://www.gnu.org/licenses/>.
*************************/


#include <algorithm>
#include <glog/logging.h>
#include <iostream>
#include <mpi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

using namespace std;

#include "Cnf.h"
#include "Dag.h"
#include "Arguments.h"
#include "gnovelty/afsat_main.hh"
#include "gnovelty/gnovelty_main.hh"
#include "Master.h"
#include "Worker.h"
#include "MPICommsInterface.h"
#include "strengthener/StrengthenerInterface.h"
#include "CnfHolder.h"
#include <zlib.h>

#include "SolutionsInterface.h"
#include "TableSolutions.h"
#include "BDDSolutions.h"

#include "mpi_global.h"

// True global variables
int world_rank; // absolute MPI global world rank
int world_size; // absolute MPI global world size
Arguments command_line_arguments; // holder for parsed command line arguments
CnfHolder* cnf_holder; // the cnf_holder object for retrieving CNF components for a dag

static inline bool using_cls_backend() {
  return command_line_arguments.helper_backend == "cls";
}

// This rank's position among the helper ranks on its own host, for binding GPUs: the helper's rank within its
// CDCL group is 0 for every group with one helper each (-k 1), so it cannot separate helpers. Collective over
// MPI_COMM_WORLD: every rank must call it, helper or not. Non-helpers get (-1, 0).
static void host_helper_position(bool is_helper, int *index, int *count) {
  MPI_Comm host, helpers;
  MPI_Comm_split_type(MPI_COMM_WORLD, MPI_COMM_TYPE_SHARED, world_rank, MPI_INFO_NULL, &host);
  MPI_Comm_split(host, is_helper ? 0 : MPI_UNDEFINED, world_rank, &helpers);
  *index = -1;
  *count = 0;
  if (helpers != MPI_COMM_NULL) {
    MPI_Comm_rank(helpers, index);
    MPI_Comm_size(helpers, count);
    MPI_Comm_free(&helpers);
  }
  MPI_Comm_free(&host);
}


// for a given message, output it to the results file
void process_solution(Dag* dag, Message* m) {
  FILE *fout;
  TEST_NOT_NULL(fout = fopen(command_line_arguments.output_filename, "a"))
  fprintf(stdout, "s SATISFIABLE\n");
  for (int i = 0; i < m->assignments.size(); i++)
    if (dag->reporting.find( abs(m->assignments[i])) )    // only print the variable if it is in reporting
      fprintf(fout, "%i ", m->assignments[i]);
  fprintf(fout, "\n");
  fclose(fout);
}



// if mode 0, we dont need to worry about any gnovelty or strengthener stuff
// and we can proceed with a tested vanilla TinySAT structure, where there is one master and the rest are tinisats.
vector<Message*> mode_0_execute(WrappedSolutionsInterface *master_implementation) {
  MPI_Comm mastercommunicator; //  = MPI_COMM_WORLD;
  vector<Message*> solutions;
  // We are assuming at least 2 processes for this task
  if (world_size < 2) {
    LOG(ERROR) << "World size must be greater than 1";
    MPI_Abort(MPI_COMM_WORLD, 1);
  }
  MPI_Comm_split(MPI_COMM_WORLD, 0, world_rank, &mastercommunicator);
  MPICommsInterface* comms = new MPICommsInterface(&mastercommunicator);
  if (world_rank == 0) { // enter the master loop if rank zero
    auto master = Master(comms,master_implementation,command_line_arguments.ENUMERATE_SOLUTIONS,command_line_arguments.BREADTH_FIRST_NODE_ALLOCATIONS,true,command_line_arguments.checkpoint_frequency);
    solutions = master.loop(command_line_arguments.checkpoint_filename);
  } else { // enter the worker loop otherwise
    Worker* worker = new Worker(cnf_holder->dag, comms, NULL, NULL, false);
    worker->loop();
    delete worker;
  }
  delete comms;
  return solutions;
}


// if mode 1, make partitions and subcommunicators to glue together gnovelties with HybridSAT solvers
// need to do some index juggling to figure out which processes should be gnovelties and linked with tinisats
// mastercommunicator holds the master and the CDCLs
vector<Message*> mode_1_execute(WrappedSolutionsInterface *master_implementation) {
  MPI_Comm subcommunicator;
  MPI_Comm mastercommunicator;
  MPI_Comm subcommunicator_strengthener;
  vector<Message*> solutions;
  // check that we can even boot a master, and one worker, with its allocated novelties
  if (world_size < 2 + command_line_arguments.novelty_number) {
    LOG(ERROR) << "World size must be at least enough to support a master, worker and associated gnovelties";
    MPI_Abort(MPI_COMM_WORLD, 1);
  }
  // group layout for workers: one CDCL process then novelty_number helpers per group
  int num_procs_per_hybrid_group = 1 + command_line_arguments.novelty_number;
  int hybrid_group_num = (world_rank - 1) / num_procs_per_hybrid_group;
  int index_in_hybrid_group = (world_rank - 1) % num_procs_per_hybrid_group;
  if (world_rank > 0 && (hybrid_group_num + 1) * num_procs_per_hybrid_group >= world_size) { // if we have an underfull final group then merge it into the previous one, to create an overfull group
    hybrid_group_num--;
    index_in_hybrid_group += 1 + (command_line_arguments.novelty_number);
  }
  int host_helper_index, host_helper_count;
  host_helper_position(world_rank > 0 && index_in_hybrid_group != 0, &host_helper_index, &host_helper_count);
  // enter the master loop if rank zero
  if (world_rank == 0) {
    // master process does not have any gNovelty helpers
    MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &subcommunicator);
    MPI_Comm_split(MPI_COMM_WORLD, 0, 0, &mastercommunicator);
    //enter master loop
    MPICommsInterface* comms = new MPICommsInterface(&mastercommunicator);
    auto master = Master(comms,master_implementation,command_line_arguments.ENUMERATE_SOLUTIONS,command_line_arguments.BREADTH_FIRST_NODE_ALLOCATIONS,true,command_line_arguments.checkpoint_frequency);
    solutions = master.loop(command_line_arguments.checkpoint_filename);
    delete comms;
  } else { // else we are a worker of some kind.
    MPI_Comm_split(MPI_COMM_WORLD, hybrid_group_num, index_in_hybrid_group, &subcommunicator);
    if (index_in_hybrid_group == 0) {
      // we are the controlling process of a HybridSatSolver group
      MPI_Comm_split(MPI_COMM_WORLD, 0, hybrid_group_num + 1, &mastercommunicator);
      MPICommsInterface* comms = new MPICommsInterface(&mastercommunicator);
      Worker* worker = new Worker(cnf_holder->dag, comms, &subcommunicator, NULL);
      worker->loop(); // enter the worker loop
      delete comms;
      delete worker;
    } else {
      // we are a gNovelty helper process
      MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &mastercommunicator);
      if (using_cls_backend()) {

        afsat_main(
            &subcommunicator,
            command_line_arguments.suggestion_size,
            command_line_arguments.cls_python_executable,
            command_line_arguments.cls_python_script,
            command_line_arguments.cls_python_activate,
            command_line_arguments.cls_visible_gpus,
            command_line_arguments.cls_gpus_per_helper,
            host_helper_index,
            host_helper_count);
      } else {
        // dump the process into gnovelty_main with the appropriate subcommunicator, and hope everything works >_<
        gnovelty_main(&subcommunicator, command_line_arguments.suggestion_size, command_line_arguments.advise_scheme, command_line_arguments.dynamic_local_search);
      }
    }
  }
  return solutions;
}


// if mode 2, make partitions and subcommunicators to glue together gnovelties with HybridSAT solvers and a strengthener each
// need to do some index juggling to figure out which processes should be gnovelties and linked with tinisats and strengthener
vector<Message*> mode_2_execute(WrappedSolutionsInterface *master_implementation) {
  MPI_Comm subcommunicator_sls;
  MPI_Comm mastercommunicator;
  MPI_Comm subcommunicator_strengthener;
  vector<Message*> solutions;
  // check that we can even boot a master, and one worker, with its allocated novelties
  if (world_size < 3 + command_line_arguments.novelty_number) {
    LOG(ERROR) << "World size must be at least enough to support a master, worker, strengthener and associated gnovelties";
    MPI_Abort(MPI_COMM_WORLD, 1);
  }
  // group layout for workers: one CDCL process, one strengthener, then novelty_number helpers per group
  int bin_index = (world_rank - 1) / (2 + command_line_arguments.novelty_number);    // groups the processes into sizes of 1+novelty_number
  int bin_modulo = (world_rank - 1) % (2 + command_line_arguments.novelty_number);   // the rank of the processes in each of the groups
  if (world_rank > 0 && (bin_index + 1) * (2 + command_line_arguments.novelty_number) >= world_size) { // if we have an underfull final group then merge it into the previous one, to create an overfull group
    bin_index--;
    bin_modulo += 2 + command_line_arguments.novelty_number;
  }
  int host_helper_index, host_helper_count;
  host_helper_position(world_rank > 0 && bin_modulo >= 2 && command_line_arguments.novelty_number > 0,
                       &host_helper_index, &host_helper_count);
  // enter the master loop if rank zero
  if (world_rank == 0) {
    MPI_Comm_split(MPI_COMM_WORLD, 0, 0, &mastercommunicator);
    MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &subcommunicator_sls);
    MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &subcommunicator_strengthener);
    //enter master loop
    MPICommsInterface* comms = new MPICommsInterface(&mastercommunicator);
    auto master = Master(comms,master_implementation,command_line_arguments.ENUMERATE_SOLUTIONS,command_line_arguments.BREADTH_FIRST_NODE_ALLOCATIONS,true,command_line_arguments.checkpoint_frequency);
    solutions = master.loop(command_line_arguments.checkpoint_filename);
    delete comms;
  } else {
    // we are a worker of some kind
    // Splitting communicators
    if (bin_modulo == 0) { // Tinisat
      MPI_Comm_split(MPI_COMM_WORLD, 0, bin_index + 1, &mastercommunicator);
      MPI_Comm_split(MPI_COMM_WORLD, bin_index, bin_modulo, &subcommunicator_sls);
      MPI_Comm_split(MPI_COMM_WORLD, bin_index, bin_modulo, &subcommunicator_strengthener);
    } else if (bin_modulo == 1) { // Strengthener
      MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &mastercommunicator);
      MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &subcommunicator_sls);
      MPI_Comm_split(MPI_COMM_WORLD, bin_index, bin_modulo, &subcommunicator_strengthener);
    } else { // SLS
      MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &mastercommunicator);
      MPI_Comm_split(MPI_COMM_WORLD, bin_index, bin_modulo, &subcommunicator_sls);
      MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &subcommunicator_strengthener);
    }
    // Loading up exectuables
    if (bin_modulo == 0) { // we are a specific HybridSatSolver
      MPICommsInterface* comms = new MPICommsInterface(&mastercommunicator);
      Worker* worker = new Worker(cnf_holder->dag, comms, &subcommunicator_sls, &subcommunicator_strengthener);
      worker->loop(); // enter the worker loop
      delete comms;
      delete worker;
    } else if (bin_modulo == 1) { // we are a strengthener instance
      strengthener_surrogate_main(&subcommunicator_strengthener, cnf_holder);
    } else if (command_line_arguments.novelty_number > 0) { // we are a helper instance
      int subcommunicator_sls_world_rank;
      MPI_Comm_rank(subcommunicator_sls, &subcommunicator_sls_world_rank);
      if (using_cls_backend()) {
        fprintf(stdout, "using CLS");
        afsat_main(
            &subcommunicator_sls,
            command_line_arguments.suggestion_size,
            command_line_arguments.cls_python_executable,
            command_line_arguments.cls_python_script,
            command_line_arguments.cls_python_activate,
            command_line_arguments.cls_visible_gpus,
            command_line_arguments.cls_gpus_per_helper,
            host_helper_index,
            host_helper_count);
      } else {
        // dump the process into gnovelty_main with the appropriate subcommunicator_sls, and hope everything works >_<
        gnovelty_main(&subcommunicator_sls, command_line_arguments.suggestion_size, command_line_arguments.advise_scheme, command_line_arguments.dynamic_local_search);
      }
    } else {
      fprintf(stdout, "using SLS");
      VLOG(2) << "process " << world_rank << " is left over and will not contribute to SAT solving" << std::endl;
    }
  }
  return solutions;
}


// if mode 3, make partitions and subcommunicators to glue together each SAT solvers and a strengthener each
vector<Message*> mode_3_execute(WrappedSolutionsInterface *master_implementation) {
  MPI_Comm mastercommunicator;
  MPI_Comm subcommunicator_strengthener;
  vector<Message*> solutions;
  // check that we can even boot a master, and one worker, with its allocated novelties
  if ((world_size >=3) && ((world_size-1)%2 ==0)) {} else {
    LOG(ERROR) << "World size must be at least enough to support a master, and worker + strengthener pairs";
    MPI_Abort(MPI_COMM_WORLD, 1);
  }
  // enter the master loop if rank zero
  if (world_rank == 0) {
    MPI_Comm_split(MPI_COMM_WORLD, 0, 0, &mastercommunicator);
    MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &subcommunicator_strengthener);
    //enter master loop
    MPICommsInterface* comms = new MPICommsInterface(&mastercommunicator);
    auto master = Master(comms,master_implementation,command_line_arguments.ENUMERATE_SOLUTIONS,command_line_arguments.BREADTH_FIRST_NODE_ALLOCATIONS,true,command_line_arguments.checkpoint_frequency);
    solutions = master.loop(command_line_arguments.checkpoint_filename);
    delete comms;
  } else {
    // we are a worker of some kind
    int bin_index = (world_rank - 1) / 2;    // groups the processes into sizes of 1+novelty_number
    int bin_modulo = (world_rank - 1) % 2;   // the rank of the processes in each of the groups
    // Splitting communicators
    if (bin_modulo == 0) { // Tinisat
      MPI_Comm_split(MPI_COMM_WORLD, 0, bin_index + 1, &mastercommunicator);
      MPI_Comm_split(MPI_COMM_WORLD, bin_index, bin_modulo, &subcommunicator_strengthener);
      MPICommsInterface* comms = new MPICommsInterface(&mastercommunicator);
      Worker* worker = new Worker(cnf_holder->dag, comms, NULL, &subcommunicator_strengthener);
      worker->loop(); // enter the worker loop
      delete comms;
      delete worker;
    } else { // Strengthener
      MPI_Comm_split(MPI_COMM_WORLD, MPI_UNDEFINED, 0, &mastercommunicator);
      MPI_Comm_split(MPI_COMM_WORLD, bin_index, bin_modulo, &subcommunicator_strengthener);
      strengthener_surrogate_main(&subcommunicator_strengthener, cnf_holder);
    }
  }
  return solutions;
}




// if mode 0, we dont need to worry about any gnovelty or strengthener stuff
// and we can proceed with a tested vanilla TinySAT structure, where there is one master and the rest are tinisats.
vector<Message*> mode_4_execute(WrappedSolutionsInterface *master_implementation) {
  MPI_Comm mastercommunicator; //  = MPI_COMM_WORLD;
  vector<Message*> solutions;
  // We are assuming at least 2 processes for this task
  if (world_size < 2) {
    LOG(ERROR) << "World size must be greater than 1";
    MPI_Abort(MPI_COMM_WORLD, 1);
  }
  MPI_Comm_split(MPI_COMM_WORLD, 0, world_rank, &mastercommunicator);
  MPICommsInterface* comms = new MPICommsInterface(&mastercommunicator);
  if (world_rank == 0) { // enter the master loop if rank zero
    auto master = Master(comms,master_implementation,command_line_arguments.ENUMERATE_SOLUTIONS,command_line_arguments.BREADTH_FIRST_NODE_ALLOCATIONS,true,command_line_arguments.checkpoint_frequency);
    solutions = master.loop(command_line_arguments.checkpoint_filename);
  } else { // enter the worker loop otherwise
    Worker* worker = new Worker(cnf_holder->dag, comms, NULL, NULL, true);
    worker->loop();
    delete worker;
  }
  delete comms;
  return solutions;
}


int main(int argc, char **argv) {
  // initialise google logging and load command line arguments
  google::InitGoogleLogging(argv[0]);
  google::InstallFailureSignalHandler();
  command_line_arguments.load(argc, argv);

  // One-sided windows, which the CDCL uses to read its helpers' suggestions (modes 1 and 2). Open MPI 2.0 to 4.1.x
  // select osc/rdma, which names a window's node-local backing file by communicator id alone, and every CDCL-helper
  // group creates its window on a communicator with the same id. Groups on one host then create, map and unlink one
  // /dev/shm file: a helper whose file another group has already unlinked fails MPI_Win_allocate and the run aborts,
  // and groups that mapped it in time silently share one window. Fixed in Open MPI 5.0 (open-mpi/ompi 9bcc823). On
  // older versions use osc/sm, whose file name includes the creating rank, with pt2pt for groups that span hosts.
  // Open MPI reads the setting at MPI_Init; one given to mpirun (--mca osc ...) or in the environment is kept. The
  // version is that of the library the run loads (MPI_Get_library_version may be called before MPI_Init), since a
  // build against 4.x can run with 5.x, which has no pt2pt component.
#if defined(OPEN_MPI)
  {
    char library_version[MPI_MAX_LIBRARY_VERSION_STRING];
    int version_length = 0, major_version = 0;
    MPI_Get_library_version(library_version, &version_length);
    if ((sscanf(library_version, "Open MPI v%d", &major_version) == 1) && (major_version >= 2) && (major_version < 5))
      setenv("OMPI_MCA_osc", "sm,pt2pt", 0);
  }
#endif

  //initialise all the MPI stuff, find out MPI world rank and size
  MPI_Init(NULL, NULL);
  MPI_Comm_rank(MPI_COMM_WORLD, &world_rank);
  MPI_Comm_size(MPI_COMM_WORLD, &world_size);

  // CLS helpers consume hybrid (native-XOR) problem files materialised per DAG
  // node. Producing those files requires -h (cnf_directory); when the cls
  // backend is selected without an explicit -h, default it to /tmp/dagster.
  // NOTE: this path must be reachable by every rank that reads node CNFs; on a
  // multi-node run point -h at shared storage instead.
  if (using_cls_backend() && command_line_arguments.cnf_directory == NULL) {
    static char default_cls_cnf_dir[] = "/tmp/dagster";
    command_line_arguments.cnf_directory = default_cls_cnf_dir;
    LOG(INFO) << "cls backend: defaulting -h cnf_directory to " << default_cls_cnf_dir;
  }

  // load the dag, and do all required CNF splitting
  Dag* dag = new Dag(command_line_arguments.dag_filename);
  cnf_holder = new CnfHolder(dag, command_line_arguments.cnf_directory, command_line_arguments.cnf_filename, 2);
  if ((command_line_arguments.cnf_directory == NULL) || (world_rank == 0))
    cnf_holder->generate_decomposition();
  else
    cnf_holder->generate_pseudo_decomposition();
  
  // initialise the respective master solution object, and populate with seed messages
  WrappedSolutionsInterface *master_implementation = NULL;
  if (world_rank == 0) {
    if (command_line_arguments.master_sub_mode==0) {
      master_implementation = new TableSolutions(dag,false);
    } else if (command_line_arguments.master_sub_mode==1) {
      master_implementation = new BDDSolutions(dag,cnf_holder->max_vc);
      if ("" != command_line_arguments.BDD_compilation_scheme) {
        VLOG(4) <<__LINE__<<__PRETTY_FUNCTION__<< "MASTER: setting compilation scheme to: "<<command_line_arguments.BDD_compilation_scheme<<".\n";
        ((BDDSolutions*)master_implementation)->set__BDD_compilation_scheme(command_line_arguments.BDD_compilation_scheme);
      } else {
        VLOG(4) <<__LINE__<<__PRETTY_FUNCTION__<<"MASTER: no BDD compilation set on command line.\n";
      }
    } else {
      VLOG(2) << "WARNING: using TableMaster in dumb mode... I hope you know what you are doing.";
      master_implementation = new TableSolutions(dag,true);
    }
    // seed dag with ininital empty messages for each node.
    for (int i = 0; i < dag->no_nodes; i++) {
      if (dag->node_status[i] == 1) {
        Message *m = new Message(i, i);
        master_implementation->add_message(m);
        delete m;
      }
    }
    //clear dag_out file
    FILE *fout;
    TEST_NOT_NULL(fout = fopen(command_line_arguments.output_filename, "w"))
    fclose(fout);

  }

  // enter into respective mode
  vector<Message*> solutions;
  if (command_line_arguments.mode == 0) {
    solutions = mode_0_execute(master_implementation);
  } else if (command_line_arguments.mode == 1) {
    solutions = mode_1_execute(master_implementation);
  } else if (command_line_arguments.mode == 2) {
    solutions = mode_2_execute(master_implementation);
  } else if (command_line_arguments.mode == 3) {
    solutions = mode_3_execute(master_implementation);
  } else if (command_line_arguments.mode == 4) {
    solutions = mode_4_execute(master_implementation);
  } else {
    throw BadParameterException("Dagster called with non existant mode");
  }
  
  // dump found solutions to output file
  for (auto it = solutions.begin(); it != solutions.end(); it++) {
    VLOG(1) << "SOLUTION: " << **it;
    process_solution(dag, *it);
  }
  // print message counts
  if (world_rank == 0) {
    if (VLOG_IS_ON(1)) {
      VLOG(0) << "MASTER: number of solutions at each node:";
      for (int i = 0; i < dag->no_nodes; i++)
        VLOG(0) << "node " << i << ": incoming " << master_implementation->get_incoming_message_count(i) << " outgoing " << master_implementation->get_outgoing_message_count(i);
      VLOG(0) << "MASTER: number of nodes in each bdd:";
      master_implementation->print_stats(false, true);
    }
    delete master_implementation;
  }
  // print exit message and cleanup
  VLOG(2) << "process " << world_rank << " exiting";
  
  delete dag;
  MPI_Finalize();
}

